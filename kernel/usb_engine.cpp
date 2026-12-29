/*
 * usb_engine.cpp - WDM USB UAC2 & DISPATCH_LEVEL DPC Isochronous Engine
 *                  with ASIO-Priority Arbitration and WaveRT Virtual Parking
 */

#include "mr3_driver.h"

static NTSTATUS SyncUrbCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);
    if (Context) {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

CMr3UsbEngine::CMr3UsbEngine()
    : m_Fdo(NULL),
      m_LowerDevice(NULL),
      m_UsbdHandle(NULL),
      m_ConfigDesc(NULL),
      m_ConfigHandle(NULL),
      m_PipeOut(NULL),
      m_PipeFb(NULL),
      m_HardwareReady(0),
      m_Owner(MR3_OWNER_NONE),
      m_PumpRunning(0),
      m_InFlightOut(0),
      m_InFlightFb(0),
      m_ConsecOutErrors(0),
      m_ConsecFbErrors(0),
      m_ActiveAlt(0),
      m_ActiveClockFreq(0),
      m_ActiveFrameBytes(8),
      m_ActiveIsDsd(FALSE),
      m_NominalF(393216),
      m_FeedbackF(393216),
      m_PacingAcc(0),
      m_ActiveUrbPackets(MR3_DEFAULT_URB_PACKETS),
      m_ActiveUrbRing(MR3_DEFAULT_URB_RING),
      m_QpcFreq(10000000LL),
      m_ParkTimerActive(FALSE),
      m_OutSubmits(0),
      m_OutCompletions(0),
      m_OutErrors(0),
      m_OutPacketErrors(0),
      m_FbCompletions(0),
      m_FbValidUpdates(0),
      m_AsioUnderruns(0),
      m_AsioPreemptCount(0),
      m_RingFillBytes(0),
      m_RingFillMinBytes(0x7FFFFFFF),
      m_RingFillMaxBytes(0)
{
    KeInitializeMutex(&m_HardwareLock, 0);
    KeInitializeSpinLock(&m_StreamLock);
    KeInitializeEvent(&m_OutDrainedEvent, NotificationEvent, TRUE);
    KeInitializeEvent(&m_FbDrainedEvent, NotificationEvent, TRUE);
    KeInitializeTimer(&m_ParkTimer);
    KeInitializeDpc(&m_ParkDpc, ParkTimerDpcRoutine, this);

    RtlZeroMemory(m_OutSlots, sizeof(m_OutSlots));
    RtlZeroMemory(m_FbSlots, sizeof(m_FbSlots));
    RtlZeroMemory(&m_WaveRt, sizeof(m_WaveRt));
    RtlZeroMemory(&m_Asio, sizeof(m_Asio));

    LARGE_INTEGER freq;
    KeQueryPerformanceCounter(&freq);
    if (freq.QuadPart > 0) {
        m_QpcFreq = freq.QuadPart;
    }
}

CMr3UsbEngine::~CMr3UsbEngine()
{
    Shutdown();
}

ULONG CMr3UsbEngine::CalcNominalFeedbackF(_In_ ULONG SampleRate, _In_ BOOLEAN IsDsd)
{
    // Wire stereo frames per 125 us microframe in Q16.16 fixed-point:
    //   PCM: (SampleRate / 8000) * 65536
    //   DSD: ((SampleRate / 32) / 8000) * 65536
    ULONGLONG frameRate = IsDsd ? ((ULONGLONG)SampleRate / 32ULL) : (ULONGLONG)SampleRate;
    ULONGLONG f = (frameRate * 65536ULL + 4000ULL) / 8000ULL;
    if (f == 0) f = 1;
    return (ULONG)f;
}

NTSTATUS CMr3UsbEngine::Initialize(_In_ PDEVICE_OBJECT Fdo)
{
    KeWaitForSingleObject(&m_HardwareLock, Executive, KernelMode, FALSE, NULL);

    m_Fdo = Fdo;
    m_LowerDevice = IoGetLowerDeviceObject(Fdo);
    if (!m_LowerDevice) {
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return STATUS_NO_SUCH_DEVICE;
    }

    NTSTATUS status = USBD_CreateHandle(
        m_Fdo,
        m_LowerDevice,
        USBD_CLIENT_CONTRACT_VERSION_602,
        MR3_POOL_TAG,
        &m_UsbdHandle
    );
    if (!NT_SUCCESS(status)) {
        ObDereferenceObject(m_LowerDevice);
        m_LowerDevice = NULL;
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return status;
    }

    status = ConfigureDevice();
    if (!NT_SUCCESS(status)) {
        USBD_CloseHandle(m_UsbdHandle);
        m_UsbdHandle = NULL;
        ObDereferenceObject(m_LowerDevice);
        m_LowerDevice = NULL;
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return status;
    }

    InterlockedExchange(&m_HardwareReady, 1);
    KeReleaseMutex(&m_HardwareLock, FALSE);
    return STATUS_SUCCESS;
}

VOID CMr3UsbEngine::Shutdown()
{
    KeWaitForSingleObject(&m_HardwareLock, Executive, KernelMode, FALSE, NULL);

    InterlockedExchange(&m_HardwareReady, 0);
    StopWaveRtParkTimerLocked();
    StopUsbPumpLocked();

    if (m_LowerDevice && m_ConfigHandle && m_ActiveAlt != 0) {
        SelectPlaybackAlt(0);
    }

    // Clear client state
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    PKEVENT asioEvt = m_Asio.UserEvent;
    m_Asio.UserEvent = NULL;
    m_Asio.Active = FALSE;
    m_Asio.SharedHeader = NULL;
    m_Asio.SharedRing = NULL;
    m_WaveRt.Active = FALSE;
    m_WaveRt.VirtualParked = FALSE;
    InterlockedExchange(&m_Owner, MR3_OWNER_NONE);
    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    if (asioEvt) {
        ObDereferenceObject(asioEvt);
    }

    if (m_ConfigDesc) {
        ExFreePoolWithTag(m_ConfigDesc, MR3_POOL_TAG);
        m_ConfigDesc = NULL;
    }
    m_ConfigHandle = NULL;
    m_PipeOut = NULL;
    m_PipeFb = NULL;

    if (m_UsbdHandle) {
        USBD_CloseHandle(m_UsbdHandle);
        m_UsbdHandle = NULL;
    }
    if (m_LowerDevice) {
        ObDereferenceObject(m_LowerDevice);
        m_LowerDevice = NULL;
    }
    m_Fdo = NULL;

    KeReleaseMutex(&m_HardwareLock, FALSE);
}

NTSTATUS CMr3UsbEngine::SubmitUrbSync(_In_ PURB Urb)
{
    if (!m_LowerDevice || !Urb) return STATUS_NO_SUCH_DEVICE;

    PIRP irp = IoAllocateIrp(m_LowerDevice->StackSize, FALSE);
    if (!irp) return STATUS_INSUFFICIENT_RESOURCES;

    KEVENT doneEvent;
    KeInitializeEvent(&doneEvent, NotificationEvent, FALSE);

    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(irp);
    next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    next->Parameters.Others.Argument1 = Urb;

    IoSetCompletionRoutine(irp, SyncUrbCompletion, &doneEvent, TRUE, TRUE, TRUE);

    NTSTATUS status = IoCallDriver(m_LowerDevice, irp);
    if (status == STATUS_PENDING) {
        LARGE_INTEGER timeout;
        timeout.QuadPart = -50LL * 1000LL * 1000LL; // 5 seconds
        NTSTATUS waitSt = KeWaitForSingleObject(&doneEvent, Executive, KernelMode, FALSE, &timeout);
        if (waitSt == STATUS_TIMEOUT) {
            IoCancelIrp(irp);
            KeWaitForSingleObject(&doneEvent, Executive, KernelMode, FALSE, NULL);
        }
    }

    status = irp->IoStatus.Status;
    IoFreeIrp(irp);
    return status;
}

NTSTATUS CMr3UsbEngine::ConfigureDevice()
{
    // Step 1: Read configuration descriptor header (9 bytes)
    PUSB_CONFIGURATION_DESCRIPTOR hdrBuf = (PUSB_CONFIGURATION_DESCRIPTOR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(USB_CONFIGURATION_DESCRIPTOR), MR3_POOL_TAG);
    PURB descUrb = (PURB)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST), MR3_POOL_TAG);
    if (!hdrBuf || !descUrb) {
        if (hdrBuf) ExFreePoolWithTag(hdrBuf, MR3_POOL_TAG);
        if (descUrb) ExFreePoolWithTag(descUrb, MR3_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    UsbBuildGetDescriptorRequest(
        descUrb,
        sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST),
        USB_CONFIGURATION_DESCRIPTOR_TYPE,
        0,
        0,
        hdrBuf,
        NULL,
        sizeof(USB_CONFIGURATION_DESCRIPTOR),
        NULL
    );

    NTSTATUS status = SubmitUrbSync(descUrb);
    USHORT totalLen = NT_SUCCESS(status) ? hdrBuf->wTotalLength : 0;
    ExFreePoolWithTag(hdrBuf, MR3_POOL_TAG);

    if (!NT_SUCCESS(status) || totalLen < sizeof(USB_CONFIGURATION_DESCRIPTOR)) {
        ExFreePoolWithTag(descUrb, MR3_POOL_TAG);
        return NT_SUCCESS(status) ? STATUS_DEVICE_DATA_ERROR : status;
    }

    // Step 2: Read full configuration descriptor
    m_ConfigDesc = (PUSB_CONFIGURATION_DESCRIPTOR)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, totalLen, MR3_POOL_TAG);
    if (!m_ConfigDesc) {
        ExFreePoolWithTag(descUrb, MR3_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(descUrb, sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST));
    UsbBuildGetDescriptorRequest(
        descUrb,
        sizeof(struct _URB_CONTROL_DESCRIPTOR_REQUEST),
        USB_CONFIGURATION_DESCRIPTOR_TYPE,
        0,
        0,
        m_ConfigDesc,
        NULL,
        totalLen,
        NULL
    );
    status = SubmitUrbSync(descUrb);
    ExFreePoolWithTag(descUrb, MR3_POOL_TAG);
    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(m_ConfigDesc, MR3_POOL_TAG);
        m_ConfigDesc = NULL;
        return status;
    }

    // Step 3: Enumerate all interfaces at AlternateSetting 0 and select configuration
    USBD_INTERFACE_LIST_ENTRY ifList[9];
    RtlZeroMemory(ifList, sizeof(ifList));
    ULONG ifCount = 0;

    PVOID startPos = m_ConfigDesc;
    while (ifCount < 8) {
        PUSB_INTERFACE_DESCRIPTOR idesc = USBD_ParseConfigurationDescriptorEx(
            m_ConfigDesc,
            startPos,
            -1, // any InterfaceNumber
            0,  // AlternateSetting 0
            -1, -1, -1
        );
        if (!idesc) break;

        ifList[ifCount].InterfaceDescriptor = idesc;
        ifList[ifCount].Interface = NULL;
        ifCount++;

        PUCHAR nextPos = (PUCHAR)idesc + idesc->bLength;
        if (nextPos >= (PUCHAR)m_ConfigDesc + m_ConfigDesc->wTotalLength) break;
        startPos = nextPos;
    }

    if (ifCount == 0) {
        ExFreePoolWithTag(m_ConfigDesc, MR3_POOL_TAG);
        m_ConfigDesc = NULL;
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    PURB cfgUrb = USBD_CreateConfigurationRequestEx(m_ConfigDesc, ifList);
    if (!cfgUrb) {
        ExFreePoolWithTag(m_ConfigDesc, MR3_POOL_TAG);
        m_ConfigDesc = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    status = SubmitUrbSync(cfgUrb);
    if (NT_SUCCESS(status)) {
        m_ConfigHandle = cfgUrb->UrbSelectConfiguration.ConfigurationHandle;
        m_ActiveAlt = 0;
    }
    // USBD_CreateConfigurationRequestEx allocates from NonPagedPool; free with ExFreePool
    ExFreePool(cfgUrb);

    if (!NT_SUCCESS(status)) {
        ExFreePoolWithTag(m_ConfigDesc, MR3_POOL_TAG);
        m_ConfigDesc = NULL;
    }
    return status;
}

NTSTATUS CMr3UsbEngine::SelectPlaybackAlt(_In_ UCHAR AltSetting)
{
    if (!m_ConfigDesc || !m_ConfigHandle) return STATUS_DEVICE_NOT_READY;

    PUSB_INTERFACE_DESCRIPTOR idesc = USBD_ParseConfigurationDescriptorEx(
        m_ConfigDesc,
        m_ConfigDesc,
        MR3_IF_PLAYBACK,
        AltSetting,
        -1, -1, -1
    );
    if (!idesc) return STATUS_NOT_SUPPORTED;

    USHORT numEps = idesc->bNumEndpoints;
    USHORT urbSize = (USHORT)GET_SELECT_INTERFACE_REQUEST_SIZE(numEps);
    PURB urb = (PURB)ExAllocatePool2(POOL_FLAG_NON_PAGED, urbSize, MR3_POOL_TAG);
    if (!urb) return STATUS_INSUFFICIENT_RESOURCES;

    UsbBuildSelectInterfaceRequest(urb, urbSize, m_ConfigHandle, MR3_IF_PLAYBACK, AltSetting);
    urb->UrbSelectInterface.Interface.Length = (USHORT)GET_USBD_INTERFACE_SIZE(numEps);
    urb->UrbSelectInterface.Interface.InterfaceNumber = MR3_IF_PLAYBACK;
    urb->UrbSelectInterface.Interface.AlternateSetting = AltSetting;
    for (USHORT i = 0; i < numEps; i++) {
        urb->UrbSelectInterface.Interface.Pipes[i].MaximumTransferSize = 65536;
    }

    NTSTATUS status = SubmitUrbSync(urb);
    if (NT_SUCCESS(status)) {
        m_PipeOut = NULL;
        m_PipeFb = NULL;
        ULONG nPipes = urb->UrbSelectInterface.Interface.NumberOfPipes;
        for (ULONG i = 0; i < nPipes; i++) {
            UCHAR ep = urb->UrbSelectInterface.Interface.Pipes[i].EndpointAddress;
            if (ep == MR3_EP_OUT) {
                m_PipeOut = urb->UrbSelectInterface.Interface.Pipes[i].PipeHandle;
            } else if (ep == MR3_EP_FB) {
                m_PipeFb = urb->UrbSelectInterface.Interface.Pipes[i].PipeHandle;
            }
        }
        m_ActiveAlt = AltSetting;
        if (AltSetting != 0 && !m_PipeOut) {
            status = STATUS_DEVICE_DATA_ERROR;
        }
    }

    ExFreePoolWithTag(urb, MR3_POOL_TAG);
    return status;
}

NTSTATUS CMr3UsbEngine::SetClockFrequency(_In_ ULONG ClockFreq)
{
    if (!m_LowerDevice) return STATUS_NO_SUCH_DEVICE;

    PULONG freqBuf = (PULONG)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(ULONG), MR3_POOL_TAG);
    PURB urb = (PURB)ExAllocatePool2(
        POOL_FLAG_NON_PAGED, sizeof(struct _URB_CONTROL_VENDOR_OR_CLASS_REQUEST), MR3_POOL_TAG);
    if (!freqBuf || !urb) {
        if (freqBuf) ExFreePoolWithTag(freqBuf, MR3_POOL_TAG);
        if (urb) ExFreePoolWithTag(urb, MR3_POOL_TAG);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    *freqBuf = ClockFreq;
    UsbBuildVendorRequest(
        urb,
        URB_FUNCTION_CLASS_INTERFACE,
        sizeof(struct _URB_CONTROL_VENDOR_OR_CLASS_REQUEST),
        USBD_TRANSFER_DIRECTION_OUT,
        0,
        0x01,                                          // UAC2 CUR
        0x0100,                                        // CS_SAM_FREQ_CONTROL << 8 | 0
        (USHORT)((MR3_CLOCK_ID << 8) | MR3_IF_AC),     // 0x0102
        freqBuf,
        NULL,
        sizeof(ULONG),
        NULL
    );

    NTSTATUS status = SubmitUrbSync(urb);
    if (NT_SUCCESS(status)) {
        m_ActiveClockFreq = ClockFreq;
    }

    ExFreePoolWithTag(urb, MR3_POOL_TAG);
    ExFreePoolWithTag(freqBuf, MR3_POOL_TAG);
    return status;
}

VOID CMr3UsbEngine::AbortPipesSync()
{
    USBD_PIPE_HANDLE pipes[2] = { m_PipeOut, m_PipeFb };
    for (int i = 0; i < 2; i++) {
        if (!pipes[i]) continue;
        PURB urb = (PURB)ExAllocatePool2(
            POOL_FLAG_NON_PAGED, sizeof(struct _URB_PIPE_REQUEST), MR3_POOL_TAG);
        if (!urb) continue;
        urb->UrbHeader.Function = URB_FUNCTION_ABORT_PIPE;
        urb->UrbHeader.Length = sizeof(struct _URB_PIPE_REQUEST);
        urb->UrbPipeRequest.PipeHandle = pipes[i];
        SubmitUrbSync(urb);
        ExFreePoolWithTag(urb, MR3_POOL_TAG);
    }
}

// ============================================================================
// DISPATCH_LEVEL Isochronous Pump Core
// ============================================================================

NTSTATUS CMr3UsbEngine::PrepareAndSubmitOutSlot(_In_ MR3_URB_SLOT* Slot)
{
    if (!Slot || !Slot->Irp || !Slot->Urb || !Slot->Buffer || !m_PipeOut) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    ULONG np = Slot->PacketCount;
    PURB urb = Slot->Urb;
    ULONG totalLen = 0;
    PKEVENT asioWakeEvent = NULL;
    PKEVENT waveNotifyCopy[MR3_MAX_NOTIFY_EVENTS];
    ULONG waveNotifyCount = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);

    ULONG curF = (ULONG)InterlockedCompareExchange(&m_FeedbackF, 0, 0);
    if (curF == 0) curF = m_NominalF;

    ULONG fb = m_ActiveFrameBytes;
    ULONG maxAlignedPkt = (MR3_MAXPKT / fb) * fb;

    for (ULONG p = 0; p < np; p++) {
        m_PacingAcc += (ULONGLONG)curF;
        ULONG frames = (ULONG)(m_PacingAcc >> 16);
        m_PacingAcc -= ((ULONGLONG)frames) << 16;
        ULONG nb = frames * fb;
        if (nb > maxAlignedPkt) nb = maxAlignedPkt;
        if (totalLen + nb > Slot->BufferCapacity) {
            nb = ((Slot->BufferCapacity - totalLen) / fb) * fb;
        }
        urb->UrbIsochronousTransfer.IsoPacket[p].Offset = totalLen;
        urb->UrbIsochronousTransfer.IsoPacket[p].Length = 0;
        urb->UrbIsochronousTransfer.IsoPacket[p].Status = 0;
        totalLen += nb;
    }

    LONG owner = m_Owner;
    if (owner == MR3_OWNER_ASIO && m_Asio.Active && m_Asio.SharedHeader && m_Asio.SharedRing) {
        MR3_SHARED_HEADER* hdr = m_Asio.SharedHeader;
        ULONG cap = m_Asio.RingCapacity;

        LONG wPos = hdr->WritePos;
        KeMemoryBarrier();
        LONG rPos = hdr->ReadPos;

        if (wPos < 0 || (ULONG)wPos >= cap) wPos = 0;
        if (rPos < 0 || (ULONG)rPos >= cap) rPos = 0;

        ULONG avail = (wPos >= rPos)
            ? (ULONG)(wPos - rPos)
            : (cap - (ULONG)rPos + (ULONG)wPos);

        ULONG take = (avail < totalLen) ? avail : totalLen;
        ULONG rem = take;
        ULONG dstOff = 0;
        ULONG curR = (ULONG)rPos;

        while (rem > 0) {
            ULONG chunk = cap - curR;
            if (chunk > rem) chunk = rem;
            RtlCopyMemory(Slot->Buffer + dstOff, m_Asio.SharedRing + curR, chunk);
            curR += chunk;
            if (curR == cap) curR = 0;
            dstOff += chunk;
            rem -= chunk;
        }

        if (take < totalLen) {
            RtlFillMemory(Slot->Buffer + take, totalLen - take, m_ActiveIsDsd ? 0x69 : 0x00);
            InterlockedIncrement(&hdr->Underruns);
            InterlockedIncrement64(&m_AsioUnderruns);
        }

        KeMemoryBarrier();
        hdr->ReadPos = (LONG)curR;

        // Update hardware-consumed ASIO sample position and QPC timestamp
        LONGLONG consumedSamples = m_ActiveIsDsd
            ? ((LONGLONG)take * 4LL)
            : ((LONGLONG)take / (LONGLONG)fb);
        InterlockedExchangeAdd64(&hdr->SamplePosition, consumedSamples);
        hdr->LastDpcQpc = KeQueryPerformanceCounter(NULL).QuadPart;

        ULONG fillAfter = avail - take;
        hdr->RingFillBytes = (LONG)fillAfter;
        m_RingFillBytes = (LONG)fillAfter;
        if ((LONG)fillAfter < m_RingFillMinBytes) {
            m_RingFillMinBytes = (LONG)fillAfter;
            hdr->RingFillMinBytes = (LONG)fillAfter;
        }
        if ((LONG)fillAfter > m_RingFillMaxBytes) {
            m_RingFillMaxBytes = (LONG)fillAfter;
            hdr->RingFillMaxBytes = (LONG)fillAfter;
        }

        if (fillAfter <= m_Asio.NotifyThresholdBytes && m_Asio.UserEvent) {
            asioWakeEvent = m_Asio.UserEvent;
            InterlockedIncrement(&hdr->NotifySignals);
        }
    } else if (owner == MR3_OWNER_WAVERT && m_WaveRt.Active && m_WaveRt.Buffer && m_WaveRt.BufferSize > 0) {
        ULONG bufSize = m_WaveRt.BufferSize;
        ULONG pos = m_WaveRt.PlayPosBytes;
        if (pos >= bufSize) pos %= bufSize;

        ULONG rem = totalLen;
        ULONG dstOff = 0;
        while (rem > 0) {
            ULONG chunk = bufSize - pos;
            if (chunk > rem) chunk = rem;
            RtlCopyMemory(Slot->Buffer + dstOff, m_WaveRt.Buffer + pos, chunk);
            pos += chunk;
            if (pos == bufSize) pos = 0;
            dstOff += chunk;
            rem -= chunk;
        }
        m_WaveRt.PlayPosBytes = pos;

        if (m_WaveRt.NotifyPeriodBytes > 0 && m_WaveRt.NotifyEventCount > 0) {
            m_WaveRt.NotifyAccumBytes += totalLen;
            if (m_WaveRt.NotifyAccumBytes >= m_WaveRt.NotifyPeriodBytes) {
                m_WaveRt.NotifyAccumBytes %= m_WaveRt.NotifyPeriodBytes;
                waveNotifyCount = m_WaveRt.NotifyEventCount;
                for (ULONG i = 0; i < waveNotifyCount; i++) {
                    waveNotifyCopy[i] = m_WaveRt.NotifyEvents[i];
                }
            }
        }
    } else {
        RtlFillMemory(Slot->Buffer, totalLen, m_ActiveIsDsd ? 0x69 : 0x00);
    }

    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    // Signal events outside spinlock to minimize lock hold time
    if (asioWakeEvent) {
        KeSetEvent(asioWakeEvent, IO_SOUND_INCREMENT, FALSE);
    }
    for (ULONG i = 0; i < waveNotifyCount; i++) {
        if (waveNotifyCopy[i]) {
            KeSetEvent(waveNotifyCopy[i], IO_SOUND_INCREMENT, FALSE);
        }
    }

    // Prepare Isochronous OUT URB with ASAP chaining
    urb->UrbIsochronousTransfer.Hdr.Function = URB_FUNCTION_ISOCH_TRANSFER;
    urb->UrbIsochronousTransfer.Hdr.Length = (USHORT)GET_ISO_URB_SIZE(np);
    urb->UrbIsochronousTransfer.Hdr.Status = 0;
    urb->UrbIsochronousTransfer.PipeHandle = m_PipeOut;
    urb->UrbIsochronousTransfer.TransferFlags = USBD_TRANSFER_DIRECTION_OUT | USBD_START_ISO_TRANSFER_ASAP;
    urb->UrbIsochronousTransfer.TransferBufferLength = totalLen;
    urb->UrbIsochronousTransfer.TransferBuffer = Slot->Buffer;
    urb->UrbIsochronousTransfer.TransferBufferMDL = NULL;
    urb->UrbIsochronousTransfer.UrbLink = NULL;
    urb->UrbIsochronousTransfer.StartFrame = 0;
    urb->UrbIsochronousTransfer.NumberOfPackets = np;
    urb->UrbIsochronousTransfer.ErrorCount = 0;

    IoReuseIrp(Slot->Irp, STATUS_SUCCESS);
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(Slot->Irp);
    next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    next->Parameters.Others.Argument1 = urb;
    IoSetCompletionRoutine(Slot->Irp, OutUrbCompletion, Slot, TRUE, TRUE, TRUE);

    InterlockedIncrement64(&m_OutSubmits);
    if (m_Owner == MR3_OWNER_ASIO && m_Asio.SharedHeader) {
        InterlockedIncrement64(&m_Asio.SharedHeader->OutSubmits);
    }

    return IoCallDriver(m_LowerDevice, Slot->Irp);
}

NTSTATUS CMr3UsbEngine::PrepareAndSubmitFbSlot(_In_ MR3_URB_SLOT* Slot)
{
    if (!Slot || !Slot->Irp || !Slot->Urb || !Slot->Buffer || !m_PipeFb) {
        return STATUS_INVALID_DEVICE_STATE;
    }

    ULONG np = Slot->PacketCount;
    PURB urb = Slot->Urb;
    ULONG totalLen = np * 4U;

    urb->UrbIsochronousTransfer.Hdr.Function = URB_FUNCTION_ISOCH_TRANSFER;
    urb->UrbIsochronousTransfer.Hdr.Length = (USHORT)GET_ISO_URB_SIZE(np);
    urb->UrbIsochronousTransfer.Hdr.Status = 0;
    urb->UrbIsochronousTransfer.PipeHandle = m_PipeFb;
    urb->UrbIsochronousTransfer.TransferFlags =
        USBD_TRANSFER_DIRECTION_IN | USBD_SHORT_TRANSFER_OK | USBD_START_ISO_TRANSFER_ASAP;
    urb->UrbIsochronousTransfer.TransferBufferLength = totalLen;
    urb->UrbIsochronousTransfer.TransferBuffer = Slot->Buffer;
    urb->UrbIsochronousTransfer.TransferBufferMDL = NULL;
    urb->UrbIsochronousTransfer.UrbLink = NULL;
    urb->UrbIsochronousTransfer.StartFrame = 0;
    urb->UrbIsochronousTransfer.NumberOfPackets = np;
    urb->UrbIsochronousTransfer.ErrorCount = 0;

    for (ULONG p = 0; p < np; p++) {
        urb->UrbIsochronousTransfer.IsoPacket[p].Offset = p * 4U;
        urb->UrbIsochronousTransfer.IsoPacket[p].Length = 0;
        urb->UrbIsochronousTransfer.IsoPacket[p].Status = 0;
    }

    IoReuseIrp(Slot->Irp, STATUS_SUCCESS);
    PIO_STACK_LOCATION next = IoGetNextIrpStackLocation(Slot->Irp);
    next->MajorFunction = IRP_MJ_INTERNAL_DEVICE_CONTROL;
    next->Parameters.DeviceIoControl.IoControlCode = IOCTL_INTERNAL_USB_SUBMIT_URB;
    next->Parameters.Others.Argument1 = urb;
    IoSetCompletionRoutine(Slot->Irp, FbUrbCompletion, Slot, TRUE, TRUE, TRUE);

    return IoCallDriver(m_LowerDevice, Slot->Irp);
}

NTSTATUS CMr3UsbEngine::OutUrbCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    MR3_URB_SLOT* slot = (MR3_URB_SLOT*)Context;
    CMr3UsbEngine* self = slot->Engine;
    NTSTATUS status = Irp->IoStatus.Status;

    InterlockedIncrement64(&self->m_OutCompletions);
    if (self->m_Owner == MR3_OWNER_ASIO && self->m_Asio.SharedHeader) {
        InterlockedIncrement64(&self->m_Asio.SharedHeader->OutCompletions);
    }

    ULONG pktErrs = slot->Urb->UrbIsochronousTransfer.ErrorCount;
    if (pktErrs > 0) {
        InterlockedExchangeAdd64(&self->m_OutPacketErrors, (LONGLONG)pktErrs);
        if (self->m_Owner == MR3_OWNER_ASIO && self->m_Asio.SharedHeader) {
            InterlockedExchangeAdd(&self->m_Asio.SharedHeader->PacketErrors, (LONG)pktErrs);
        }
    }

    if (InterlockedCompareExchange(&self->m_PumpRunning, 0, 0) == 0) {
        slot->InFlight = FALSE;
        if (InterlockedDecrement(&self->m_InFlightOut) == 0) {
            KeSetEvent(&self->m_OutDrainedEvent, IO_NO_INCREMENT, FALSE);
        }
        return STATUS_MORE_PROCESSING_REQUIRED;
    }

    if (NT_SUCCESS(status)) {
        InterlockedExchange(&self->m_ConsecOutErrors, 0);
        // Happy path: resubmit immediately at DISPATCH_LEVEL (zero jitter)
        self->PrepareAndSubmitOutSlot(slot);
        return STATUS_MORE_PROCESSING_REQUIRED;
    }

    // Error path: never recurse synchronously inside completion routine
    InterlockedIncrement64(&self->m_OutErrors);
    if (self->m_Owner == MR3_OWNER_ASIO && self->m_Asio.SharedHeader) {
        InterlockedIncrement(&self->m_Asio.SharedHeader->UsbErrors);
    }

    LONG consec = InterlockedIncrement(&self->m_ConsecOutErrors);
    BOOLEAN fatal = (status == STATUS_CANCELLED ||
                     status == STATUS_DEVICE_NOT_CONNECTED ||
                     status == STATUS_NO_SUCH_DEVICE ||
                     consec > 16);

    if (!fatal && InterlockedCompareExchange(&self->m_PumpRunning, 0, 0) != 0) {
        if (KeInsertQueueDpc(&slot->RetryDpc, NULL, NULL)) {
            return STATUS_MORE_PROCESSING_REQUIRED;
        }
    }

    slot->InFlight = FALSE;
    if (InterlockedDecrement(&self->m_InFlightOut) == 0) {
        KeSetEvent(&self->m_OutDrainedEvent, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

VOID CMr3UsbEngine::OutRetryDpcRoutine(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2
)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    MR3_URB_SLOT* slot = (MR3_URB_SLOT*)DeferredContext;
    if (!slot || !slot->Engine) return;
    CMr3UsbEngine* self = slot->Engine;

    if (InterlockedCompareExchange(&self->m_PumpRunning, 0, 0) == 0) {
        slot->InFlight = FALSE;
        if (InterlockedDecrement(&self->m_InFlightOut) == 0) {
            KeSetEvent(&self->m_OutDrainedEvent, IO_NO_INCREMENT, FALSE);
        }
        return;
    }

    self->PrepareAndSubmitOutSlot(slot);
}

NTSTATUS CMr3UsbEngine::FbUrbCompletion(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP Irp,
    _In_reads_opt_(_Inexpressible_("varies")) PVOID Context
)
{
    UNREFERENCED_PARAMETER(DeviceObject);

    MR3_URB_SLOT* slot = (MR3_URB_SLOT*)Context;
    CMr3UsbEngine* self = slot->Engine;
    NTSTATUS status = Irp->IoStatus.Status;

    InterlockedIncrement64(&self->m_FbCompletions);

    if (NT_SUCCESS(status)) {
        InterlockedExchange(&self->m_ConsecFbErrors, 0);
        PURB urb = slot->Urb;
        ULONG count = urb->UrbIsochronousTransfer.NumberOfPackets;
        if (count > slot->PacketCount) count = slot->PacketCount;

        // Read newest valid 4-byte Q16.16 feedback sample within +/-5% of nominal
        ULONG nom = self->m_NominalF;
        ULONG tol = (nom / 20U) + 64U;
        ULONG lo = (nom > tol) ? (nom - tol) : 1U;
        ULONG hi = nom + tol;

        for (LONG i = (LONG)count - 1; i >= 0; i--) {
            USBD_ISO_PACKET_DESCRIPTOR& pk = urb->UrbIsochronousTransfer.IsoPacket[i];
            if (USBD_SUCCESS(pk.Status) && pk.Length == 4 && pk.Offset + 4 <= slot->BufferCapacity) {
                ULONG v = 0;
                RtlCopyMemory(&v, slot->Buffer + pk.Offset, 4);
                if (v >= lo && v <= hi) {
                    InterlockedExchange(&self->m_FeedbackF, (LONG)v);
                    InterlockedIncrement64(&self->m_FbValidUpdates);
                    if (self->m_Owner == MR3_OWNER_ASIO && self->m_Asio.SharedHeader) {
                        self->m_Asio.SharedHeader->FeedbackF = (LONG)v;
                        InterlockedIncrement64(&self->m_Asio.SharedHeader->FbUpdates);
                    }
                }
                break;
            }
        }

        if (InterlockedCompareExchange(&self->m_PumpRunning, 0, 0) != 0) {
            self->PrepareAndSubmitFbSlot(slot);
            return STATUS_MORE_PROCESSING_REQUIRED;
        }
    } else {
        LONG consec = InterlockedIncrement(&self->m_ConsecFbErrors);
        BOOLEAN fatal = (status == STATUS_CANCELLED ||
                         status == STATUS_DEVICE_NOT_CONNECTED ||
                         status == STATUS_NO_SUCH_DEVICE ||
                         consec > 16);
        if (!fatal && InterlockedCompareExchange(&self->m_PumpRunning, 0, 0) != 0) {
            if (KeInsertQueueDpc(&slot->RetryDpc, NULL, NULL)) {
                return STATUS_MORE_PROCESSING_REQUIRED;
            }
        }
    }

    slot->InFlight = FALSE;
    if (InterlockedDecrement(&self->m_InFlightFb) == 0) {
        KeSetEvent(&self->m_FbDrainedEvent, IO_NO_INCREMENT, FALSE);
    }
    return STATUS_MORE_PROCESSING_REQUIRED;
}

VOID CMr3UsbEngine::FbRetryDpcRoutine(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2
)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    MR3_URB_SLOT* slot = (MR3_URB_SLOT*)DeferredContext;
    if (!slot || !slot->Engine) return;
    CMr3UsbEngine* self = slot->Engine;

    if (InterlockedCompareExchange(&self->m_PumpRunning, 0, 0) == 0) {
        slot->InFlight = FALSE;
        if (InterlockedDecrement(&self->m_InFlightFb) == 0) {
            KeSetEvent(&self->m_FbDrainedEvent, IO_NO_INCREMENT, FALSE);
        }
        return;
    }

    self->PrepareAndSubmitFbSlot(slot);
}

// ============================================================================
// Pump Lifecycle (always called under m_HardwareLock at PASSIVE_LEVEL)
// ============================================================================

NTSTATUS CMr3UsbEngine::StartUsbPumpLocked(
    _In_ UCHAR AltSetting,
    _In_ ULONG ClockFreq,
    _In_ ULONG FrameBytes,
    _In_ BOOLEAN IsDsd,
    _In_ ULONG NominalF,
    _In_ ULONG UrbPackets,
    _In_ ULONG UrbRing
)
{
    if (!m_HardwareReady || !m_LowerDevice || !m_UsbdHandle) {
        return STATUS_DEVICE_NOT_READY;
    }

    StopUsbPumpLocked();

    NTSTATUS status = SelectPlaybackAlt(AltSetting);
    if (!NT_SUCCESS(status)) return status;

    status = SetClockFrequency(ClockFreq);
    if (!NT_SUCCESS(status)) {
        SelectPlaybackAlt(0);
        return status;
    }

    // Clamp URB parameters (High-Speed bInterval=1 requires multiple of 8 microframes)
    if (UrbPackets < MR3_MIN_URB_PACKETS) UrbPackets = MR3_MIN_URB_PACKETS;
    if (UrbPackets > MR3_MAX_URB_PACKETS) UrbPackets = MR3_MAX_URB_PACKETS;
    UrbPackets = ((UrbPackets + 7U) / 8U) * 8U;

    if (UrbRing < MR3_MIN_URB_RING) UrbRing = MR3_MIN_URB_RING;
    if (UrbRing > MR3_MAX_URB_RING) UrbRing = MR3_MAX_URB_RING;

    m_ActiveFrameBytes = FrameBytes;
    m_ActiveIsDsd = IsDsd;
    m_NominalF = NominalF;
    InterlockedExchange(&m_FeedbackF, (LONG)NominalF);
    m_PacingAcc = 0;
    m_ActiveUrbPackets = UrbPackets;
    m_ActiveUrbRing = UrbRing;
    InterlockedExchange(&m_ConsecOutErrors, 0);
    InterlockedExchange(&m_ConsecFbErrors, 0);

    m_RingFillMinBytes = 0x7FFFFFFF;
    m_RingFillMaxBytes = 0;

    // Allocate OUT slots
    ULONG outBufCap = UrbPackets * MR3_MAXPKT;
    for (ULONG i = 0; i < UrbRing; i++) {
        MR3_URB_SLOT* s = &m_OutSlots[i];
        RtlZeroMemory(s, sizeof(*s));
        s->Engine = this;
        s->PacketCount = UrbPackets;
        s->BufferCapacity = outBufCap;
        s->IsFeedback = FALSE;
        KeInitializeDpc(&s->RetryDpc, OutRetryDpcRoutine, s);

        s->Irp = IoAllocateIrp(m_LowerDevice->StackSize, FALSE);
        s->Buffer = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, outBufCap, MR3_POOL_TAG);
        NTSTATUS ust = USBD_IsochUrbAllocate(m_UsbdHandle, UrbPackets, &s->Urb);
        if (!s->Irp || !s->Buffer || !NT_SUCCESS(ust) || !s->Urb) {
            StopUsbPumpLocked();
            SelectPlaybackAlt(0);
            return STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    // Allocate Feedback IN slots (if EP 0x83 is present)
    if (m_PipeFb) {
        ULONG fbBufCap = MR3_FB_PACKETS_PER_URB * 4U;
        for (ULONG i = 0; i < MR3_FB_RING_SLOTS; i++) {
            MR3_URB_SLOT* s = &m_FbSlots[i];
            RtlZeroMemory(s, sizeof(*s));
            s->Engine = this;
            s->PacketCount = MR3_FB_PACKETS_PER_URB;
            s->BufferCapacity = fbBufCap;
            s->IsFeedback = TRUE;
            KeInitializeDpc(&s->RetryDpc, FbRetryDpcRoutine, s);

            s->Irp = IoAllocateIrp(m_LowerDevice->StackSize, FALSE);
            s->Buffer = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, fbBufCap, MR3_POOL_TAG);
            NTSTATUS ust = USBD_IsochUrbAllocate(m_UsbdHandle, MR3_FB_PACKETS_PER_URB, &s->Urb);
            if (!s->Irp || !s->Buffer || !NT_SUCCESS(ust) || !s->Urb) {
                StopUsbPumpLocked();
                SelectPlaybackAlt(0);
                return STATUS_INSUFFICIENT_RESOURCES;
            }
        }
    }

    KeClearEvent(&m_OutDrainedEvent);
    if (m_PipeFb) {
        KeClearEvent(&m_FbDrainedEvent);
    } else {
        KeSetEvent(&m_FbDrainedEvent, IO_NO_INCREMENT, FALSE);
    }

    InterlockedExchange(&m_InFlightOut, (LONG)UrbRing);
    InterlockedExchange(&m_InFlightFb, m_PipeFb ? (LONG)MR3_FB_RING_SLOTS : 0);
    InterlockedExchange(&m_PumpRunning, 1);

    // Kick off OUT pipeline
    for (ULONG i = 0; i < UrbRing; i++) {
        m_OutSlots[i].InFlight = TRUE;
        PrepareAndSubmitOutSlot(&m_OutSlots[i]);
    }

    // Kick off Feedback IN pipeline
    if (m_PipeFb) {
        for (ULONG i = 0; i < MR3_FB_RING_SLOTS; i++) {
            m_FbSlots[i].InFlight = TRUE;
            PrepareAndSubmitFbSlot(&m_FbSlots[i]);
        }
    }

    return STATUS_SUCCESS;
}

VOID CMr3UsbEngine::StopUsbPumpLocked()
{
    if (InterlockedExchange(&m_PumpRunning, 0) != 0) {
        AbortPipesSync();

        LARGE_INTEGER timeout;
        timeout.QuadPart = -20LL * 1000LL * 1000LL; // 2 seconds
        KeWaitForSingleObject(&m_OutDrainedEvent, Executive, KernelMode, FALSE, &timeout);
        KeWaitForSingleObject(&m_FbDrainedEvent, Executive, KernelMode, FALSE, &timeout);
        KeFlushQueuedDpcs();
    }

    for (ULONG i = 0; i < MR3_MAX_URB_RING; i++) {
        MR3_URB_SLOT* s = &m_OutSlots[i];
        if (s->Urb && m_UsbdHandle) {
            USBD_UrbFree(m_UsbdHandle, s->Urb);
            s->Urb = NULL;
        }
        if (s->Irp) {
            IoFreeIrp(s->Irp);
            s->Irp = NULL;
        }
        if (s->Buffer) {
            ExFreePoolWithTag(s->Buffer, MR3_POOL_TAG);
            s->Buffer = NULL;
        }
        s->InFlight = FALSE;
    }

    for (ULONG i = 0; i < MR3_FB_RING_SLOTS; i++) {
        MR3_URB_SLOT* s = &m_FbSlots[i];
        if (s->Urb && m_UsbdHandle) {
            USBD_UrbFree(m_UsbdHandle, s->Urb);
            s->Urb = NULL;
        }
        if (s->Irp) {
            IoFreeIrp(s->Irp);
            s->Irp = NULL;
        }
        if (s->Buffer) {
            ExFreePoolWithTag(s->Buffer, MR3_POOL_TAG);
            s->Buffer = NULL;
        }
        s->InFlight = FALSE;
    }

    InterlockedExchange(&m_InFlightOut, 0);
    InterlockedExchange(&m_InFlightFb, 0);
    KeSetEvent(&m_OutDrainedEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&m_FbDrainedEvent, IO_NO_INCREMENT, FALSE);
}

// ============================================================================
// WaveRT Virtual Parking Timer (keeps Windows Audio Engine smooth while ASIO owns DAC)
// ============================================================================

VOID CMr3UsbEngine::StartWaveRtParkTimerLocked()
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    m_WaveRt.VirtualParked = TRUE;
    m_WaveRt.ParkLastQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    m_WaveRt.ParkFracTicks = 0;
    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    if (!m_ParkTimerActive) {
        LARGE_INTEGER due;
        due.QuadPart = -20000LL; // 2 ms
        KeSetTimerEx(&m_ParkTimer, due, 2 /* ms */, &m_ParkDpc);
        m_ParkTimerActive = TRUE;
    }
}

VOID CMr3UsbEngine::StopWaveRtParkTimerLocked()
{
    if (m_ParkTimerActive) {
        KeCancelTimer(&m_ParkTimer);
        KeFlushQueuedDpcs();
        m_ParkTimerActive = FALSE;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    m_WaveRt.VirtualParked = FALSE;
    KeReleaseSpinLock(&m_StreamLock, oldIrql);
}

VOID CMr3UsbEngine::ParkTimerDpcRoutine(
    _In_ PKDPC Dpc,
    _In_opt_ PVOID DeferredContext,
    _In_opt_ PVOID SystemArgument1,
    _In_opt_ PVOID SystemArgument2
)
{
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(SystemArgument1);
    UNREFERENCED_PARAMETER(SystemArgument2);

    CMr3UsbEngine* self = (CMr3UsbEngine*)DeferredContext;
    if (!self) return;

    PKEVENT notifyCopy[MR3_MAX_NOTIFY_EVENTS];
    ULONG notifyCount = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&self->m_StreamLock, &oldIrql);

    if (self->m_WaveRt.Active && self->m_WaveRt.VirtualParked &&
        self->m_WaveRt.BufferSize > 0 && self->m_QpcFreq > 0) {

        LONGLONG now = KeQueryPerformanceCounter(NULL).QuadPart;
        LONGLONG delta = now - self->m_WaveRt.ParkLastQpc;
        if (delta > 0) {
            self->m_WaveRt.ParkLastQpc = now;
            ULONGLONG num = (ULONGLONG)delta * (ULONGLONG)self->m_WaveRt.SampleRate + self->m_WaveRt.ParkFracTicks;
            ULONGLONG frames = num / (ULONGLONG)self->m_QpcFreq;
            self->m_WaveRt.ParkFracTicks = num % (ULONGLONG)self->m_QpcFreq;

            ULONG advanceBytes = (ULONG)(frames * (ULONGLONG)self->m_WaveRt.FrameBytes);
            if (advanceBytes > 0) {
                self->m_WaveRt.PlayPosBytes =
                    (self->m_WaveRt.PlayPosBytes + advanceBytes) % self->m_WaveRt.BufferSize;

                if (self->m_WaveRt.NotifyPeriodBytes > 0 && self->m_WaveRt.NotifyEventCount > 0) {
                    self->m_WaveRt.NotifyAccumBytes += advanceBytes;
                    if (self->m_WaveRt.NotifyAccumBytes >= self->m_WaveRt.NotifyPeriodBytes) {
                        self->m_WaveRt.NotifyAccumBytes %= self->m_WaveRt.NotifyPeriodBytes;
                        notifyCount = self->m_WaveRt.NotifyEventCount;
                        for (ULONG i = 0; i < notifyCount; i++) {
                            notifyCopy[i] = self->m_WaveRt.NotifyEvents[i];
                        }
                    }
                }
            }
        }
    }

    KeReleaseSpinLock(&self->m_StreamLock, oldIrql);

    for (ULONG i = 0; i < notifyCount; i++) {
        if (notifyCopy[i]) {
            KeSetEvent(notifyCopy[i], IO_SOUND_INCREMENT, FALSE);
        }
    }
}

// ============================================================================
// WaveRT Client Control (PASSIVE_LEVEL)
// ============================================================================

NTSTATUS CMr3UsbEngine::WaveRtStart(
    _In_ PUCHAR Buffer,
    _In_ ULONG  BufferSize,
    _In_ ULONG  SampleRate,
    _In_ ULONG  BitsPerSample,
    _In_ ULONG  NotificationCount
)
{
    if (!Buffer || BufferSize == 0) return STATUS_INVALID_PARAMETER;

    UCHAR alt = (BitsPerSample == 16) ? 1 : (BitsPerSample == 24) ? 2 : 3;
    ULONG frameBytes = (BitsPerSample / 8U) * 2U;
    if (frameBytes != 4 && frameBytes != 6 && frameBytes != 8) return STATUS_INVALID_PARAMETER;

    KeWaitForSingleObject(&m_HardwareLock, Executive, KernelMode, FALSE, NULL);

    if (!m_HardwareReady) {
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    m_WaveRt.Buffer = Buffer;
    m_WaveRt.BufferSize = BufferSize;
    m_WaveRt.SampleRate = SampleRate;
    m_WaveRt.BitsPerSample = BitsPerSample;
    m_WaveRt.FrameBytes = frameBytes;
    m_WaveRt.AltSetting = alt;
    m_WaveRt.NotificationCount = (NotificationCount > 0) ? NotificationCount : 1;
    m_WaveRt.NotifyPeriodBytes = BufferSize / m_WaveRt.NotificationCount;
    m_WaveRt.PlayPosBytes = 0;
    m_WaveRt.NotifyAccumBytes = 0;
    m_WaveRt.Active = TRUE;
    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    // ASIO PRIORITY: if ASIO owns the hardware, silently park WaveRT without touching USB!
    if (m_Owner == MR3_OWNER_ASIO) {
        StartWaveRtParkTimerLocked();
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return STATUS_SUCCESS;
    }

    // Otherwise WaveRT takes USB hardware
    ULONG nominalF = CalcNominalFeedbackF(SampleRate, FALSE);
    InterlockedExchange(&m_Owner, MR3_OWNER_WAVERT);
    // Use 4 ms USB pipeline (4 x 1 ms) for smooth Windows WaveRT PCM
    NTSTATUS status = StartUsbPumpLocked(alt, SampleRate, frameBytes, FALSE, nominalF, 8, 4);
    if (!NT_SUCCESS(status)) {
        InterlockedExchange(&m_Owner, MR3_OWNER_NONE);
        KeAcquireSpinLock(&m_StreamLock, &oldIrql);
        m_WaveRt.Active = FALSE;
        KeReleaseSpinLock(&m_StreamLock, oldIrql);
    }

    KeReleaseMutex(&m_HardwareLock, FALSE);
    return status;
}

VOID CMr3UsbEngine::WaveRtStop()
{
    KeWaitForSingleObject(&m_HardwareLock, Executive, KernelMode, FALSE, NULL);

    StopWaveRtParkTimerLocked();

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    m_WaveRt.Active = FALSE;
    m_WaveRt.VirtualParked = FALSE;
    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    if (m_Owner == MR3_OWNER_WAVERT) {
        StopUsbPumpLocked();
        InterlockedExchange(&m_Owner, MR3_OWNER_NONE);
        if (m_HardwareReady) {
            SelectPlaybackAlt(0);
        }
    }

    KeReleaseMutex(&m_HardwareLock, FALSE);
}

VOID CMr3UsbEngine::WaveRtUpdateBuffer(
    _In_opt_ PUCHAR Buffer,
    _In_ ULONG BufferSize,
    _In_ ULONG NotificationCount
)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    m_WaveRt.Buffer = Buffer;
    m_WaveRt.BufferSize = BufferSize;
    m_WaveRt.NotificationCount = (NotificationCount > 0) ? NotificationCount : 1;
    m_WaveRt.NotifyPeriodBytes = (BufferSize > 0) ? (BufferSize / m_WaveRt.NotificationCount) : 0;
    m_WaveRt.PlayPosBytes = 0;
    m_WaveRt.NotifyAccumBytes = 0;
    KeReleaseSpinLock(&m_StreamLock, oldIrql);
}

NTSTATUS CMr3UsbEngine::WaveRtRegisterNotificationEvent(_In_ PKEVENT Event)
{
    if (!Event) return STATUS_INVALID_PARAMETER;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);

    for (ULONG i = 0; i < m_WaveRt.NotifyEventCount; i++) {
        if (m_WaveRt.NotifyEvents[i] == Event) {
            KeReleaseSpinLock(&m_StreamLock, oldIrql);
            return STATUS_SUCCESS;
        }
    }
    if (m_WaveRt.NotifyEventCount >= MR3_MAX_NOTIFY_EVENTS) {
        KeReleaseSpinLock(&m_StreamLock, oldIrql);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    m_WaveRt.NotifyEvents[m_WaveRt.NotifyEventCount++] = Event;

    KeReleaseSpinLock(&m_StreamLock, oldIrql);
    return STATUS_SUCCESS;
}

NTSTATUS CMr3UsbEngine::WaveRtUnregisterNotificationEvent(_In_ PKEVENT Event)
{
    if (!Event) return STATUS_INVALID_PARAMETER;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);

    for (ULONG i = 0; i < m_WaveRt.NotifyEventCount; i++) {
        if (m_WaveRt.NotifyEvents[i] == Event) {
            for (ULONG j = i + 1; j < m_WaveRt.NotifyEventCount; j++) {
                m_WaveRt.NotifyEvents[j - 1] = m_WaveRt.NotifyEvents[j];
            }
            m_WaveRt.NotifyEventCount--;
            m_WaveRt.NotifyEvents[m_WaveRt.NotifyEventCount] = NULL;
            KeReleaseSpinLock(&m_StreamLock, oldIrql);
            return STATUS_SUCCESS;
        }
    }

    KeReleaseSpinLock(&m_StreamLock, oldIrql);
    return STATUS_NOT_FOUND;
}

VOID CMr3UsbEngine::WaveRtGetPosition(_Out_ KSAUDIO_POSITION* Position)
{
    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);

    ULONG dmaPos = m_WaveRt.PlayPosBytes;
    ULONG size = m_WaveRt.BufferSize;
    if (size > 0) {
        // dmaPos is where our USB DPC has already read up to (WriteOffset).
        // Actual playback on the DAC lags by the in-flight USB FIFO (~4 ms).
        ULONG fifoBytes = WaveRtGetFifoBytes();
        if (fifoBytes >= size / 2U) fifoBytes = size / 4U;
        if (m_WaveRt.VirtualParked) fifoBytes = 0;

        ULONG playPos = (dmaPos >= fifoBytes) ? (dmaPos - fifoBytes) : (size - (fifoBytes - dmaPos));
        Position->PlayOffset = playPos;
        Position->WriteOffset = dmaPos;
    } else {
        Position->PlayOffset = 0;
        Position->WriteOffset = 0;
    }

    KeReleaseSpinLock(&m_StreamLock, oldIrql);
}

ULONG CMr3UsbEngine::WaveRtGetFifoBytes() const
{
    ULONG rate = (m_WaveRt.SampleRate > 0) ? m_WaveRt.SampleRate : 48000;
    ULONG fb = (m_WaveRt.FrameBytes > 0) ? m_WaveRt.FrameBytes : 8;
    // 4 ms USB in-flight pipeline
    return (ULONG)(((ULONGLONG)rate * (ULONGLONG)fb * 4ULL) / 1000ULL);
}

// ============================================================================
// ASIO Client Control (PASSIVE_LEVEL — ALWAYS PREEMPTS WAVERT!)
// ============================================================================

NTSTATUS CMr3UsbEngine::AsioStart(
    _In_ const MR3_ASIO_START_IN* In,
    _In_ MR3_SHARED_HEADER* SharedHeader,
    _In_ PUCHAR SharedRing,
    _In_ ULONG  RingCapacity,
    _In_ PKEVENT UserEvent,
    _Out_ MR3_ASIO_START_OUT* Out
)
{
    if (!In || !SharedHeader || !SharedRing || RingCapacity < 4096 || !Out) {
        return STATUS_INVALID_PARAMETER;
    }

    BOOLEAN isDsd = (In->IsDsd != 0);
    UCHAR alt = 3;
    ULONG frameBytes = 8;
    ULONG clockFreq = In->SampleRate;

    if (isDsd) {
        if (In->SampleRate != 2822400 && In->SampleRate != 5644800 && In->SampleRate != 11289600) {
            return STATUS_INVALID_PARAMETER;
        }
        alt = 4;
        frameBytes = 8;
        clockFreq = In->SampleRate / 32U;
    } else {
        if (In->SampleRate != 44100 && In->SampleRate != 48000 &&
            In->SampleRate != 88200 && In->SampleRate != 96000 &&
            In->SampleRate != 176400 && In->SampleRate != 192000 &&
            In->SampleRate != 352800 && In->SampleRate != 384000) {
            return STATUS_INVALID_PARAMETER;
        }
        if (In->PcmBits == 16) { alt = 1; frameBytes = 4; }
        else if (In->PcmBits == 24) { alt = 2; frameBytes = 6; }
        else if (In->PcmBits == 32) { alt = 3; frameBytes = 8; }
        else return STATUS_INVALID_PARAMETER;
    }

    ULONG urbPackets = (In->UrbPackets > 0) ? In->UrbPackets : MR3_DEFAULT_URB_PACKETS;
    if (urbPackets < MR3_MIN_URB_PACKETS) urbPackets = MR3_MIN_URB_PACKETS;
    if (urbPackets > MR3_MAX_URB_PACKETS) urbPackets = MR3_MAX_URB_PACKETS;
    urbPackets = ((urbPackets + 7U) / 8U) * 8U;

    ULONG urbRing = (In->UrbRing > 0) ? In->UrbRing : MR3_DEFAULT_URB_RING;
    if (urbRing < MR3_MIN_URB_RING) urbRing = MR3_MIN_URB_RING;
    if (urbRing > MR3_MAX_URB_RING) urbRing = MR3_MAX_URB_RING;

    ULONG nominalF = CalcNominalFeedbackF(In->SampleRate, isDsd);

    KeWaitForSingleObject(&m_HardwareLock, Executive, KernelMode, FALSE, NULL);

    if (!m_HardwareReady) {
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return STATUS_DEVICE_NOT_READY;
    }

    // Only one ASIO stream at a time
    if (m_Owner == MR3_OWNER_ASIO) {
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return STATUS_DEVICE_BUSY;
    }

    // PREEMPT WaveRT cleanly if Windows PCM is currently playing!
    BOOLEAN preemptedWaveRt = FALSE;
    if (m_Owner == MR3_OWNER_WAVERT) {
        StopUsbPumpLocked();
        StartWaveRtParkTimerLocked();
        InterlockedIncrement64(&m_AsioPreemptCount);
        preemptedWaveRt = TRUE;
    }

    // Initialize shared header kernel fields (preserve user's prefilled WritePos!)
    SharedHeader->Magic = MR3_SHARED_MAGIC;
    SharedHeader->AbiVersion = MR3_ABI_VERSION;
    SharedHeader->RingCapacity = RingCapacity;
    SharedHeader->FrameBytes = frameBytes;
    SharedHeader->ReadPos = 0;
    SharedHeader->FeedbackF = (LONG)nominalF;
    SharedHeader->Underruns = 0;
    SharedHeader->UsbErrors = 0;
    SharedHeader->PacketErrors = 0;
    SharedHeader->SamplePosition = 0;
    SharedHeader->LastDpcQpc = KeQueryPerformanceCounter(NULL).QuadPart;
    SharedHeader->QpcFrequency = m_QpcFreq;
    SharedHeader->OutSubmits = 0;
    SharedHeader->OutCompletions = 0;
    SharedHeader->FbUpdates = 0;
    SharedHeader->RingFillBytes = SharedHeader->WritePos;
    SharedHeader->RingFillMinBytes = 0x7FFFFFFF;
    SharedHeader->RingFillMaxBytes = 0;
    SharedHeader->NotifySignals = 0;

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    m_Asio.Active = TRUE;
    m_Asio.IsDsd = isDsd;
    m_Asio.SampleRate = In->SampleRate;
    m_Asio.ClockFreq = clockFreq;
    m_Asio.PcmBits = In->PcmBits;
    m_Asio.FrameBytes = frameBytes;
    m_Asio.AltSetting = alt;
    m_Asio.AsioBufferSamples = In->AsioBufferSamples;
    m_Asio.AsioBlockBytes = In->AsioBlockBytes;
    m_Asio.NotifyThresholdBytes = In->NotifyThresholdBytes;
    m_Asio.UrbPackets = urbPackets;
    m_Asio.UrbRing = urbRing;
    m_Asio.SharedHeader = SharedHeader;
    m_Asio.SharedRing = SharedRing;
    m_Asio.RingCapacity = RingCapacity;
    m_Asio.UserEvent = UserEvent; // caller transferred reference
    InterlockedExchange(&m_Owner, MR3_OWNER_ASIO);
    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    NTSTATUS status = StartUsbPumpLocked(alt, clockFreq, frameBytes, isDsd, nominalF, urbPackets, urbRing);
    if (!NT_SUCCESS(status)) {
        KeAcquireSpinLock(&m_StreamLock, &oldIrql);
        m_Asio.Active = FALSE;
        m_Asio.SharedHeader = NULL;
        m_Asio.SharedRing = NULL;
        m_Asio.UserEvent = NULL;
        InterlockedExchange(&m_Owner, MR3_OWNER_NONE);
        KeReleaseSpinLock(&m_StreamLock, oldIrql);

        // Restore WaveRT if we preempted it
        if (preemptedWaveRt && m_WaveRt.Active) {
            StopWaveRtParkTimerLocked();
            ULONG wf = CalcNominalFeedbackF(m_WaveRt.SampleRate, FALSE);
            InterlockedExchange(&m_Owner, MR3_OWNER_WAVERT);
            StartUsbPumpLocked(m_WaveRt.AltSetting, m_WaveRt.SampleRate, m_WaveRt.FrameBytes, FALSE, wf, 8, 4);
        }

        KeReleaseMutex(&m_HardwareLock, FALSE);
        return status;
    }

    SharedHeader->Active = 1;

    Out->EffectiveUrbPackets = urbPackets;
    Out->EffectiveUrbRing = urbRing;
    Out->NominalFeedbackF = nominalF;
    // Wire USB pipeline latency in ASIO samples = (urbRing * urbPackets / 8 ms) * SampleRate / 1000
    ULONGLONG usbMs = ((ULONGLONG)urbRing * (ULONGLONG)urbPackets) / 8ULL;
    Out->WireLatencySamples = (ULONG)(((ULONGLONG)In->SampleRate * usbMs) / 1000ULL);

    KeReleaseMutex(&m_HardwareLock, FALSE);
    return STATUS_SUCCESS;
}

VOID CMr3UsbEngine::AsioStop()
{
    KeWaitForSingleObject(&m_HardwareLock, Executive, KernelMode, FALSE, NULL);

    if (m_Owner != MR3_OWNER_ASIO) {
        KeReleaseMutex(&m_HardwareLock, FALSE);
        return;
    }

    StopUsbPumpLocked();

    KIRQL oldIrql;
    KeAcquireSpinLock(&m_StreamLock, &oldIrql);
    if (m_Asio.SharedHeader) {
        m_Asio.SharedHeader->Active = 0;
    }
    PKEVENT oldEvt = m_Asio.UserEvent;
    m_Asio.UserEvent = NULL;
    m_Asio.Active = FALSE;
    m_Asio.SharedHeader = NULL;
    m_Asio.SharedRing = NULL;
    BOOLEAN resumeWaveRt = m_WaveRt.Active;
    UCHAR waveAlt = m_WaveRt.AltSetting;
    ULONG waveRate = m_WaveRt.SampleRate;
    ULONG waveFrameBytes = m_WaveRt.FrameBytes;
    InterlockedExchange(&m_Owner, MR3_OWNER_NONE);
    KeReleaseSpinLock(&m_StreamLock, oldIrql);

    if (oldEvt) {
        ObDereferenceObject(oldEvt);
    }

    // Automatically hand DAC back to Windows WaveRT PCM if a stream is active!
    if (resumeWaveRt && m_HardwareReady) {
        StopWaveRtParkTimerLocked();
        ULONG wf = CalcNominalFeedbackF(waveRate, FALSE);
        InterlockedExchange(&m_Owner, MR3_OWNER_WAVERT);
        NTSTATUS st = StartUsbPumpLocked(waveAlt, waveRate, waveFrameBytes, FALSE, wf, 8, 4);
        if (!NT_SUCCESS(st)) {
            InterlockedExchange(&m_Owner, MR3_OWNER_NONE);
        }
    } else if (m_HardwareReady) {
        SelectPlaybackAlt(0);
    }

    KeReleaseMutex(&m_HardwareLock, FALSE);
}

// ============================================================================
// Telemetry / Capabilities
// ============================================================================

VOID CMr3UsbEngine::GetCaps(_Out_ MR3_CAPS* Caps)
{
    RtlZeroMemory(Caps, sizeof(*Caps));
    Caps->AbiVersion = MR3_ABI_VERSION;
    Caps->HardwareReady = (ULONG)m_HardwareReady;
    Caps->CurrentOwner = (ULONG)m_Owner;
    Caps->WaveRtActive = m_WaveRt.Active ? 1U : 0U;
    Caps->DefaultUrbPackets = MR3_DEFAULT_URB_PACKETS;
    Caps->DefaultUrbRing = MR3_DEFAULT_URB_RING;
    Caps->MaxPacketSize = MR3_MAXPKT;
}

VOID CMr3UsbEngine::GetStats(_Out_ MR3_STATS* Stats)
{
    RtlZeroMemory(Stats, sizeof(*Stats));
    Stats->CurrentOwner = (ULONG)m_Owner;
    Stats->WaveRtActive = m_WaveRt.Active ? 1U : 0U;
    Stats->WaveRtPreempted = (m_WaveRt.Active && m_WaveRt.VirtualParked) ? 1U : 0U;
    Stats->ActiveAltSetting = m_ActiveAlt;
    Stats->ActiveClockFreq = m_ActiveClockFreq;
    Stats->UrbPackets = m_ActiveUrbPackets;
    Stats->UrbRing = m_ActiveUrbRing;
    Stats->FeedbackF = (ULONG)InterlockedCompareExchange(&m_FeedbackF, 0, 0);
    Stats->OutSubmits = (ULONGLONG)m_OutSubmits;
    Stats->OutCompletions = (ULONGLONG)m_OutCompletions;
    Stats->OutErrors = (ULONGLONG)m_OutErrors;
    Stats->OutPacketErrors = (ULONGLONG)m_OutPacketErrors;
    Stats->FbCompletions = (ULONGLONG)m_FbCompletions;
    Stats->FbValidUpdates = (ULONGLONG)m_FbValidUpdates;
    Stats->AsioUnderruns = (ULONGLONG)m_AsioUnderruns;
    Stats->AsioPreemptCount = (ULONGLONG)m_AsioPreemptCount;
    Stats->RingFillBytes = (ULONG)m_RingFillBytes;
    Stats->RingFillMinBytes = (m_RingFillMinBytes == 0x7FFFFFFF) ? 0U : (ULONG)m_RingFillMinBytes;
    Stats->RingFillMaxBytes = (ULONG)m_RingFillMaxBytes;
}
