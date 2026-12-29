/*
 * adapter.cpp - DriverEntry, PortCls Adapter Plumbing, PnP Safety, and
 *               \Device\MoonRiver3Asio Control Device / IOCTL Dispatcher
 */

#include "mr3_driver.h"

extern "C" const GUID GUID_DEVCLASS_MR3_ASIO_CTRL;

// ============================================================================
// Non-paged kernel C++ operator new / delete
// ============================================================================

void* __cdecl operator new(size_t size)
{
    if (size == 0) size = 1;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, MR3_POOL_TAG);
}

void* __cdecl operator new[](size_t size)
{
    if (size == 0) size = 1;
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, MR3_POOL_TAG);
}

void __cdecl operator delete(void* ptr, size_t size) noexcept
{
    UNREFERENCED_PARAMETER(size);
    if (ptr) ExFreePoolWithTag(ptr, MR3_POOL_TAG);
}

void __cdecl operator delete[](void* ptr) noexcept
{
    if (ptr) ExFreePoolWithTag(ptr, MR3_POOL_TAG);
}

void __cdecl operator delete[](void* ptr, size_t size) noexcept
{
    UNREFERENCED_PARAMETER(size);
    if (ptr) ExFreePoolWithTag(ptr, MR3_POOL_TAG);
}

// ============================================================================
// Global driver state
// ============================================================================

static PDEVICE_OBJECT    g_ControlDevice = NULL;
static BOOLEAN           g_SymLinkCreated = FALSE;
static PDRIVER_UNLOAD    g_OrigDriverUnload = NULL;

static FAST_MUTEX        g_EngineRegLock;
static EX_RUNDOWN_REF    g_EngineRundown;
static CMr3UsbEngine*    g_ActiveEngine = NULL;

CMr3UsbEngine* Mr3AcquireGlobalEngine()
{
    if (!ExAcquireRundownProtection(&g_EngineRundown)) {
        return NULL;
    }
    CMr3UsbEngine* eng = g_ActiveEngine;
    if (!eng) {
        ExReleaseRundownProtection(&g_EngineRundown);
        return NULL;
    }
    return eng;
}

VOID Mr3ReleaseGlobalEngine()
{
    ExReleaseRundownProtection(&g_EngineRundown);
}

// ============================================================================
// Shared memory map / unmap helpers (PASSIVE_LEVEL)
// ============================================================================

static VOID UnmapAndStopForFileCtx(_In_ MR3_CONTROL_FILE_CTX* Ctx)
{
    ExAcquireFastMutex(&Ctx->Lock);

    if (Ctx->OwnsAsioStream) {
        CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
        if (eng) {
            eng->AsioStop();
            Mr3ReleaseGlobalEngine();
        }
        Ctx->OwnsAsioStream = FALSE;
    }

    if (Ctx->UserMappedVa && Ctx->SharedMdl && Ctx->OwnerProcess) {
        BOOLEAN attached = FALSE;
        KAPC_STATE apcState;
        if (PsGetCurrentProcess() != Ctx->OwnerProcess) {
            KeStackAttachProcess(Ctx->OwnerProcess, &apcState);
            attached = TRUE;
        }
        MmUnmapLockedPages(Ctx->UserMappedVa, Ctx->SharedMdl);
        if (attached) {
            KeUnstackDetachProcess(&apcState);
        }
        Ctx->UserMappedVa = NULL;
    }

    if (Ctx->OwnerProcess) {
        ObDereferenceObject(Ctx->OwnerProcess);
        Ctx->OwnerProcess = NULL;
    }
    if (Ctx->SharedMdl) {
        IoFreeMdl(Ctx->SharedMdl);
        Ctx->SharedMdl = NULL;
    }
    if (Ctx->KernelSharedBuf) {
        ExFreePoolWithTag(Ctx->KernelSharedBuf, MR3_POOL_TAG);
        Ctx->KernelSharedBuf = NULL;
    }
    Ctx->SharedTotalSize = 0;

    ExReleaseFastMutex(&Ctx->Lock);
}

static NTSTATUS MapSharedBufferForFileCtx(
    _In_  MR3_CONTROL_FILE_CTX* Ctx,
    _Out_ MR3_MAP_OUT* Out
)
{
    ExAcquireFastMutex(&Ctx->Lock);

    if (Ctx->UserMappedVa) {
        // Already mapped on this handle: return existing mapping
        Out->UserAddress = (ULONGLONG)(ULONG_PTR)Ctx->UserMappedVa;
        Out->TotalBytes = Ctx->SharedTotalSize;
        Out->HeaderBytes = MR3_SHARED_HEADER_SIZE;
        Out->RingCapacity = MR3_SHARED_RING_CAPACITY;
        Out->Reserved = 0;
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_SUCCESS;
    }

    PVOID kbuf = ExAllocatePool2(POOL_FLAG_NON_PAGED, MR3_SHARED_TOTAL_SIZE, MR3_POOL_TAG);
    if (!kbuf) {
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(kbuf, MR3_SHARED_TOTAL_SIZE);

    MR3_SHARED_HEADER* hdr = (MR3_SHARED_HEADER*)kbuf;
    hdr->Magic = MR3_SHARED_MAGIC;
    hdr->AbiVersion = MR3_ABI_VERSION;
    hdr->RingCapacity = MR3_SHARED_RING_CAPACITY;
    hdr->FrameBytes = 8;

    PMDL mdl = IoAllocateMdl(kbuf, MR3_SHARED_TOTAL_SIZE, FALSE, FALSE, NULL);
    if (!mdl) {
        ExFreePoolWithTag(kbuf, MR3_POOL_TAG);
        ExReleaseFastMutex(&Ctx->Lock);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    MmBuildMdlForNonPagedPool(mdl);

    PVOID userVa = NULL;
    NTSTATUS status = STATUS_SUCCESS;
    __try {
        userVa = MmMapLockedPagesSpecifyCache(
            mdl,
            UserMode,
            MmCached,
            NULL,
            FALSE,
            NormalPagePriority | MdlMappingNoExecute
        );
        if (!userVa) {
            status = STATUS_INSUFFICIENT_RESOURCES;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
        userVa = NULL;
    }

    if (!NT_SUCCESS(status) || !userVa) {
        IoFreeMdl(mdl);
        ExFreePoolWithTag(kbuf, MR3_POOL_TAG);
        ExReleaseFastMutex(&Ctx->Lock);
        return NT_SUCCESS(status) ? STATUS_INSUFFICIENT_RESOURCES : status;
    }

    PEPROCESS proc = PsGetCurrentProcess();
    ObReferenceObject(proc);

    Ctx->KernelSharedBuf = kbuf;
    Ctx->SharedMdl = mdl;
    Ctx->UserMappedVa = userVa;
    Ctx->OwnerProcess = proc;
    Ctx->SharedTotalSize = MR3_SHARED_TOTAL_SIZE;

    Out->UserAddress = (ULONGLONG)(ULONG_PTR)userVa;
    Out->TotalBytes = MR3_SHARED_TOTAL_SIZE;
    Out->HeaderBytes = MR3_SHARED_HEADER_SIZE;
    Out->RingCapacity = MR3_SHARED_RING_CAPACITY;
    Out->Reserved = 0;

    ExReleaseFastMutex(&Ctx->Lock);
    return STATUS_SUCCESS;
}

// ============================================================================
// Control Device (\Device\MoonRiver3Asio) IRP Dispatch
// ============================================================================

static NTSTATUS HandleControlCreate(_In_ PIRP Irp, _In_ PIO_STACK_LOCATION Sp)
{
    MR3_CONTROL_FILE_CTX* ctx = new MR3_CONTROL_FILE_CTX();
    if (!ctx) {
        Irp->IoStatus.Status = STATUS_INSUFFICIENT_RESOURCES;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(ctx, sizeof(*ctx));
    ExInitializeFastMutex(&ctx->Lock);
    Sp->FileObject->FsContext = ctx;

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS HandleControlCleanup(_In_ PIRP Irp, _In_ PIO_STACK_LOCATION Sp)
{
    MR3_CONTROL_FILE_CTX* ctx = (MR3_CONTROL_FILE_CTX*)Sp->FileObject->FsContext;
    if (ctx) {
        UnmapAndStopForFileCtx(ctx);
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS HandleControlClose(_In_ PIRP Irp, _In_ PIO_STACK_LOCATION Sp)
{
    MR3_CONTROL_FILE_CTX* ctx = (MR3_CONTROL_FILE_CTX*)Sp->FileObject->FsContext;
    if (ctx) {
        UnmapAndStopForFileCtx(ctx);
        Sp->FileObject->FsContext = NULL;
        delete ctx;
    }

    Irp->IoStatus.Status = STATUS_SUCCESS;
    Irp->IoStatus.Information = 0;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return STATUS_SUCCESS;
}

static NTSTATUS HandleControlIoctl(_In_ PIRP Irp, _In_ PIO_STACK_LOCATION Sp)
{
    ULONG code = Sp->Parameters.DeviceIoControl.IoControlCode;
    ULONG inLen = Sp->Parameters.DeviceIoControl.InputBufferLength;
    ULONG outLen = Sp->Parameters.DeviceIoControl.OutputBufferLength;
    PVOID buf = Irp->AssociatedIrp.SystemBuffer;
    MR3_CONTROL_FILE_CTX* ctx = (MR3_CONTROL_FILE_CTX*)Sp->FileObject->FsContext;

    NTSTATUS status = STATUS_INVALID_DEVICE_REQUEST;
    ULONG_PTR info = 0;

    if (!ctx) {
        Irp->IoStatus.Status = STATUS_INVALID_HANDLE;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_INVALID_HANDLE;
    }

    switch (code) {
    case IOCTL_MR3_GET_CAPS: {
        if (outLen < sizeof(MR3_CAPS) || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        MR3_CAPS* caps = (MR3_CAPS*)buf;
        CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
        if (eng) {
            eng->GetCaps(caps);
            Mr3ReleaseGlobalEngine();
        } else {
            RtlZeroMemory(caps, sizeof(*caps));
            caps->AbiVersion = MR3_ABI_VERSION;
            caps->HardwareReady = 0;
            caps->DefaultUrbPackets = MR3_DEFAULT_URB_PACKETS;
            caps->DefaultUrbRing = MR3_DEFAULT_URB_RING;
            caps->MaxPacketSize = MR3_MAXPKT;
        }
        info = sizeof(MR3_CAPS);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_MR3_GET_STATS: {
        if (outLen < sizeof(MR3_STATS) || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        MR3_STATS* stats = (MR3_STATS*)buf;
        CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
        if (eng) {
            eng->GetStats(stats);
            Mr3ReleaseGlobalEngine();
            info = sizeof(MR3_STATS);
            status = STATUS_SUCCESS;
        } else {
            status = STATUS_DEVICE_NOT_CONNECTED;
        }
        break;
    }

    case IOCTL_MR3_ASIO_MAP: {
        if (outLen < sizeof(MR3_MAP_OUT) || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }
        status = MapSharedBufferForFileCtx(ctx, (MR3_MAP_OUT*)buf);
        if (NT_SUCCESS(status)) {
            info = sizeof(MR3_MAP_OUT);
        }
        break;
    }

    case IOCTL_MR3_ASIO_UNMAP: {
        UnmapAndStopForFileCtx(ctx);
        status = STATUS_SUCCESS;
        break;
    }

    case IOCTL_MR3_ASIO_START: {
        if (inLen < sizeof(MR3_ASIO_START_IN) || outLen < sizeof(MR3_ASIO_START_OUT) || !buf) {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        // Copy input before writing output (METHOD_BUFFERED shares SystemBuffer)
        MR3_ASIO_START_IN startIn;
        RtlCopyMemory(&startIn, buf, sizeof(startIn));

        ExAcquireFastMutex(&ctx->Lock);
        if (!ctx->KernelSharedBuf || !ctx->UserMappedVa) {
            ExReleaseFastMutex(&ctx->Lock);
            status = STATUS_INVALID_DEVICE_STATE;
            break;
        }

        PKEVENT userEvent = NULL;
        if (startIn.UserEventHandle != 0) {
            status = ObReferenceObjectByHandle(
                (HANDLE)(ULONG_PTR)startIn.UserEventHandle,
                EVENT_MODIFY_STATE,
                *ExEventObjectType,
                Irp->RequestorMode,
                (PVOID*)&userEvent,
                NULL
            );
            if (!NT_SUCCESS(status)) {
                ExReleaseFastMutex(&ctx->Lock);
                break;
            }
        }

        CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
        if (!eng) {
            if (userEvent) ObDereferenceObject(userEvent);
            ExReleaseFastMutex(&ctx->Lock);
            status = STATUS_DEVICE_NOT_CONNECTED;
            break;
        }

        MR3_SHARED_HEADER* hdr = (MR3_SHARED_HEADER*)ctx->KernelSharedBuf;
        PUCHAR ring = (PUCHAR)ctx->KernelSharedBuf + MR3_SHARED_HEADER_SIZE;
        MR3_ASIO_START_OUT startOut;
        RtlZeroMemory(&startOut, sizeof(startOut));

        status = eng->AsioStart(
            &startIn,
            hdr,
            ring,
            MR3_SHARED_RING_CAPACITY,
            userEvent,
            &startOut
        );

        Mr3ReleaseGlobalEngine();

        if (NT_SUCCESS(status)) {
            ctx->OwnsAsioStream = TRUE;
            RtlCopyMemory(buf, &startOut, sizeof(startOut));
            info = sizeof(MR3_ASIO_START_OUT);
        } else {
            if (userEvent) ObDereferenceObject(userEvent);
        }

        ExReleaseFastMutex(&ctx->Lock);
        break;
    }

    case IOCTL_MR3_ASIO_STOP: {
        ExAcquireFastMutex(&ctx->Lock);
        if (ctx->OwnsAsioStream) {
            CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
            if (eng) {
                eng->AsioStop();
                Mr3ReleaseGlobalEngine();
            }
            ctx->OwnsAsioStream = FALSE;
        }
        ExReleaseFastMutex(&ctx->Lock);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        status = STATUS_INVALID_DEVICE_REQUEST;
        break;
    }

    Irp->IoStatus.Status = status;
    Irp->IoStatus.Information = info;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return status;
}

// ============================================================================
// Top-level IRP dispatch wrappers (Control Device vs PortCls FDO)
// ============================================================================

static NTSTATUS Mr3DispatchCreate(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    if (DeviceObject == g_ControlDevice) {
        return HandleControlCreate(Irp, IoGetCurrentIrpStackLocation(Irp));
    }
    return PcDispatchIrp(DeviceObject, Irp);
}

static NTSTATUS Mr3DispatchCleanup(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    if (DeviceObject == g_ControlDevice) {
        return HandleControlCleanup(Irp, IoGetCurrentIrpStackLocation(Irp));
    }
    return PcDispatchIrp(DeviceObject, Irp);
}

static NTSTATUS Mr3DispatchClose(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    if (DeviceObject == g_ControlDevice) {
        return HandleControlClose(Irp, IoGetCurrentIrpStackLocation(Irp));
    }
    return PcDispatchIrp(DeviceObject, Irp);
}

static NTSTATUS Mr3DispatchDeviceControl(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    if (DeviceObject == g_ControlDevice) {
        return HandleControlIoctl(Irp, IoGetCurrentIrpStackLocation(Irp));
    }
    return PcDispatchIrp(DeviceObject, Irp);
}

static NTSTATUS Mr3DispatchPnp(_In_ PDEVICE_OBJECT DeviceObject, _In_ PIRP Irp)
{
    if (DeviceObject == g_ControlDevice) {
        Irp->IoStatus.Status = STATUS_NOT_SUPPORTED;
        Irp->IoStatus.Information = 0;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return STATUS_NOT_SUPPORTED;
    }

    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(Irp);
    UCHAR minor = sp->MinorFunction;

    if (minor == IRP_MN_SURPRISE_REMOVAL) {
        // Stop USB pump and release lower device before PortCls forwards surprise removal
        CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
        if (eng) {
            eng->Shutdown();
            Mr3ReleaseGlobalEngine();
        }
        return PcDispatchIrp(DeviceObject, Irp);
    }

    if (minor == IRP_MN_REMOVE_DEVICE) {
        // Step 1: Stop USB engine while FDO and lower device are still valid
        CMr3UsbEngine* eng = Mr3AcquireGlobalEngine();
        if (eng) {
            eng->Shutdown();
            Mr3ReleaseGlobalEngine();
        }

        // Step 2: Let PortCls tear down WaveRT/Topology miniports while engine object still exists
        NTSTATUS status = PcDispatchIrp(DeviceObject, Irp);

        // Step 3: Drain all control-device IOCTLs and delete the engine object
        ExAcquireFastMutex(&g_EngineRegLock);
        if (g_ActiveEngine) {
            ExWaitForRundownProtectionRelease(&g_EngineRundown);
            CMr3UsbEngine* oldEng = g_ActiveEngine;
            g_ActiveEngine = NULL;
            delete oldEng;
        }
        ExReleaseFastMutex(&g_EngineRegLock);

        return status;
    }

    return PcDispatchIrp(DeviceObject, Irp);
}

// ============================================================================
// PortCls StartDevice / AddDevice / DriverUnload / DriverEntry
// ============================================================================

static NTSTATUS StartDevice(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_ PRESOURCELIST ResourceList
)
{
    UNREFERENCED_PARAMETER(Irp);

    CMr3UsbEngine* engine = new CMr3UsbEngine();
    if (!engine) return STATUS_INSUFFICIENT_RESOURCES;

    NTSTATUS status = engine->Initialize(DeviceObject);
    if (!NT_SUCCESS(status)) {
        delete engine;
        return status;
    }

    // Register active engine for \Device\MoonRiver3Asio IOCTLs
    ExAcquireFastMutex(&g_EngineRegLock);
    if (g_ActiveEngine) {
        ExWaitForRundownProtectionRelease(&g_EngineRundown);
        g_ActiveEngine->Shutdown();
        delete g_ActiveEngine;
        g_ActiveEngine = NULL;
    }
    g_ActiveEngine = engine;
    ExReInitializeRundownProtection(&g_EngineRundown);
    ExReleaseFastMutex(&g_EngineRegLock);

    // Create PortCls WaveRT + Topology subdevices for Windows PCM Speaker output
    PPORT pWavePort = NULL;
    PUNKNOWN pWaveMiniport = NULL;
    PPORT pTopoPort = NULL;
    PUNKNOWN pTopoMiniport = NULL;

    status = PcNewPort(&pWavePort, CLSID_PortWaveRT);
    if (NT_SUCCESS(status)) {
        status = Mr3CreateMiniportWaveRT(&pWaveMiniport, engine);
    }
    if (NT_SUCCESS(status)) {
        status = pWavePort->Init(DeviceObject, Irp, pWaveMiniport, NULL, ResourceList);
    }
    if (NT_SUCCESS(status)) {
        status = PcRegisterSubdevice(DeviceObject, L"WaveSpeaker", pWavePort);
    }

    if (NT_SUCCESS(status)) {
        status = PcNewPort(&pTopoPort, CLSID_PortTopology);
    }
    if (NT_SUCCESS(status)) {
        status = Mr3CreateMiniportTopology(&pTopoMiniport);
    }
    if (NT_SUCCESS(status)) {
        status = pTopoPort->Init(DeviceObject, Irp, pTopoMiniport, NULL, ResourceList);
    }
    if (NT_SUCCESS(status)) {
        status = PcRegisterSubdevice(DeviceObject, L"TopologySpeaker", pTopoPort);
    }

    if (NT_SUCCESS(status)) {
        status = PcRegisterPhysicalConnection(
            DeviceObject,
            pWavePort,
            MR3_WAVE_PIN_RENDER_BRIDGE,
            pTopoPort,
            MR3_TOPO_PIN_WAVEOUT_SOURCE
        );
    }

    if (pWaveMiniport) pWaveMiniport->Release();
    if (pWavePort) pWavePort->Release();
    if (pTopoMiniport) pTopoMiniport->Release();
    if (pTopoPort) pTopoPort->Release();

    if (!NT_SUCCESS(status)) {
        ExAcquireFastMutex(&g_EngineRegLock);
        if (g_ActiveEngine == engine) {
            ExWaitForRundownProtectionRelease(&g_EngineRundown);
            g_ActiveEngine = NULL;
        }
        ExReleaseFastMutex(&g_EngineRegLock);
        engine->Shutdown();
        delete engine;
    }

    return status;
}

static NTSTATUS AddDevice(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject
)
{
    return PcAddAdapterDevice(
        DriverObject,
        PhysicalDeviceObject,
        StartDevice,
        2, // WaveSpeaker + TopologySpeaker
        0
    );
}

static VOID Mr3DriverUnload(_In_ PDRIVER_OBJECT DriverObject)
{
    ExAcquireFastMutex(&g_EngineRegLock);
    if (g_ActiveEngine) {
        ExWaitForRundownProtectionRelease(&g_EngineRundown);
        g_ActiveEngine->Shutdown();
        delete g_ActiveEngine;
        g_ActiveEngine = NULL;
    }
    ExReleaseFastMutex(&g_EngineRegLock);

    if (g_SymLinkCreated) {
        UNICODE_STRING dosName;
        RtlInitUnicodeString(&dosName, MR3_DOS_DEVICE_NAME);
        IoDeleteSymbolicLink(&dosName);
        g_SymLinkCreated = FALSE;
    }
    if (g_ControlDevice) {
        IoDeleteDevice(g_ControlDevice);
        g_ControlDevice = NULL;
    }

    if (g_OrigDriverUnload) {
        g_OrigDriverUnload(DriverObject);
    }
}

extern "C" NTSTATUS DriverEntry(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPathName
)
{
    ExInitializeFastMutex(&g_EngineRegLock);
    ExInitializeRundownProtection(&g_EngineRundown);
    // Start in rundown-completed state until StartDevice registers an active engine
    ExWaitForRundownProtectionRelease(&g_EngineRundown);

    NTSTATUS status = PcInitializeAdapterDriver(DriverObject, RegistryPathName, AddDevice);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    // Create standalone control device \Device\MoonRiver3Asio accessible to standard users
    UNICODE_STRING devName;
    UNICODE_STRING dosName;
    RtlInitUnicodeString(&devName, MR3_KERNEL_DEVICE_NAME);
    RtlInitUnicodeString(&dosName, MR3_DOS_DEVICE_NAME);

    status = IoCreateDeviceSecure(
        DriverObject,
        0,
        &devName,
        FILE_DEVICE_MR3_AUDIO,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &SDDL_DEVOBJ_SYS_ALL_ADM_RWX_WORLD_RW_RES_R,
        &GUID_DEVCLASS_MR3_ASIO_CTRL,
        &g_ControlDevice
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    g_ControlDevice->Flags |= DO_BUFFERED_IO;
    status = IoCreateSymbolicLink(&dosName, &devName);
    if (!NT_SUCCESS(status)) {
        IoDeleteDevice(g_ControlDevice);
        g_ControlDevice = NULL;
        return status;
    }
    g_SymLinkCreated = TRUE;
    g_ControlDevice->Flags &= ~DO_DEVICE_INITIALIZING;

    // Wrap dispatch routines to route \Device\MoonRiver3Asio vs PortCls FDO
    DriverObject->MajorFunction[IRP_MJ_CREATE] = Mr3DispatchCreate;
    DriverObject->MajorFunction[IRP_MJ_CLEANUP] = Mr3DispatchCleanup;
    DriverObject->MajorFunction[IRP_MJ_CLOSE] = Mr3DispatchClose;
    DriverObject->MajorFunction[IRP_MJ_DEVICE_CONTROL] = Mr3DispatchDeviceControl;
    DriverObject->MajorFunction[IRP_MJ_PNP] = Mr3DispatchPnp;

    g_OrigDriverUnload = DriverObject->DriverUnload;
    DriverObject->DriverUnload = Mr3DriverUnload;

    return STATUS_SUCCESS;
}
