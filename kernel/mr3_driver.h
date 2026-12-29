/*
 * mr3_driver.h - Internal kernel header for MOONDROP MOONRIVER 3 Unified Audio Driver
 *
 * Unified WDM PortCls + USB UAC2 kernel driver (mr3audio.sys):
 *   - WaveRT + Topology miniports -> standard Windows PCM Speaker endpoint
 *   - Control device \Device\MoonRiver3Asio -> zero-copy kernel-DPC ASIO (PCM + Native DSD)
 *   - ASIO priority arbitration -> ASIO immediately preempts WaveRT and restores it on stop
 *
 * License: MIT
 */

#ifndef MR3_DRIVER_H
#define MR3_DRIVER_H

#define PC_NEW_NAMES 1
#define _NEW_DELETE_OPERATORS_ 1

#include <ntifs.h>
#include <portcls.h>
#include <stdunk.h>
#include <ks.h>
#include <ksmedia.h>
extern "C" {
#include <usb.h>
#include <usbdi.h>
#include <usbdlib.h>
#include <wdmsec.h>
}

#include "../shared/mr3_ioctl.h"

#define MR3_POOL_TAG             '3RMM'

// Hardware constants (verified on MOONRIVER 3, VID 35D8 / PID 43DA)
#define MR3_VID                  0x35D8
#define MR3_PID                  0x43DA
#define MR3_IF_AC                2
#define MR3_IF_PLAYBACK          3
#define MR3_CLOCK_ID             1
#define MR3_EP_OUT               0x07
#define MR3_EP_FB                0x83
#define MR3_MAXPKT               776U
#define MR3_FB_RING_SLOTS        2U
#define MR3_FB_PACKETS_PER_URB   2U     // bInterval=4 -> 1 ms/packet -> 2 ms/URB, continuous

#define MR3_MAX_NOTIFY_EVENTS    8U

// Pin IDs for PortCls WaveRT & Topology filters
enum {
    MR3_WAVE_PIN_RENDER_SINK   = 0,
    MR3_WAVE_PIN_RENDER_BRIDGE = 1,
    MR3_WAVE_PIN_COUNT         = 2
};

enum {
    MR3_TOPO_PIN_WAVEOUT_SOURCE = 0,
    MR3_TOPO_PIN_LINEOUT_DEST   = 1,
    MR3_TOPO_PIN_COUNT          = 2
};

// Non-paged kernel C++ operator new / delete
void* __cdecl operator new(size_t size);
void* __cdecl operator new[](size_t size);
void __cdecl operator delete(void* ptr, size_t size) noexcept;
void __cdecl operator delete[](void* ptr) noexcept;
void __cdecl operator delete[](void* ptr, size_t size) noexcept;

// Forward declarations
class CMr3UsbEngine;

struct MR3_URB_SLOT {
    CMr3UsbEngine* Engine;
    PIRP           Irp;
    PURB           Urb;
    PUCHAR         Buffer;
    ULONG          BufferCapacity;
    ULONG          PacketCount;
    BOOLEAN        IsFeedback;
    BOOLEAN        InFlight;
    KDPC           RetryDpc;
};

struct MR3_WAVERT_CLIENT {
    BOOLEAN        Active;          // TRUE while KSSTATE_RUN
    BOOLEAN        VirtualParked;   // TRUE while preempted by ASIO
    PUCHAR         Buffer;          // Kernel VA of WaveRT cyclic buffer
    ULONG          BufferSize;      // Bytes
    ULONG          SampleRate;      // Hz
    ULONG          BitsPerSample;   // 16, 24, or 32
    ULONG          FrameBytes;      // 4, 6, or 8
    UCHAR          AltSetting;      // 1, 2, or 3
    ULONG          NotificationCount;
    ULONG          NotifyPeriodBytes;
    ULONG          PlayPosBytes;
    ULONG          NotifyAccumBytes;
    LONGLONG       ParkLastQpc;
    ULONGLONG      ParkFracTicks;
    PKEVENT        NotifyEvents[MR3_MAX_NOTIFY_EVENTS];
    ULONG          NotifyEventCount;
};

struct MR3_ASIO_CLIENT {
    BOOLEAN            Active;
    BOOLEAN            IsDsd;
    ULONG              SampleRate;       // PCM Hz or DSD bit rate
    ULONG              ClockFreq;        // UAC2 clock Hz
    ULONG              PcmBits;
    ULONG              FrameBytes;       // 4, 6, or 8
    UCHAR              AltSetting;       // 1, 2, 3, or 4
    ULONG              AsioBufferSamples;
    ULONG              AsioBlockBytes;
    ULONG              NotifyThresholdBytes;
    ULONG              UrbPackets;
    ULONG              UrbRing;
    MR3_SHARED_HEADER* SharedHeader;     // Kernel VA of shared header
    PUCHAR             SharedRing;       // Kernel VA of shared ring payload
    ULONG              RingCapacity;     // Multiple of 24 bytes
    PKEVENT            UserEvent;        // Referenced user-mode KEVENT
};

// Per-file-object context for \Device\MoonRiver3Asio handles
struct MR3_CONTROL_FILE_CTX {
    FAST_MUTEX         Lock;
    BOOLEAN            OwnsAsioStream;
    PVOID              KernelSharedBuf;
    PMDL               SharedMdl;
    PVOID              UserMappedVa;
    PEPROCESS          OwnerProcess;
    ULONG              SharedTotalSize;
};

// Core USB UAC2 + DPC Isochronous Engine + Arbitration
class CMr3UsbEngine {
public:
    CMr3UsbEngine();
    ~CMr3UsbEngine();

    NTSTATUS Initialize(_In_ PDEVICE_OBJECT Fdo);
    VOID     Shutdown();

    // Queries
    BOOLEAN  IsHardwareReady() const { return m_HardwareReady != 0; }
    VOID     GetCaps(_Out_ MR3_CAPS* Caps);
    VOID     GetStats(_Out_ MR3_STATS* Stats);

    // WaveRT interface (PASSIVE_LEVEL except GetWaveRtPosition / RegisterNotify)
    NTSTATUS WaveRtStart(
        _In_ PUCHAR Buffer,
        _In_ ULONG  BufferSize,
        _In_ ULONG  SampleRate,
        _In_ ULONG  BitsPerSample,
        _In_ ULONG  NotificationCount
    );
    VOID     WaveRtStop();
    VOID     WaveRtUpdateBuffer(
        _In_opt_ PUCHAR Buffer,
        _In_ ULONG BufferSize,
        _In_ ULONG NotificationCount
    );
    NTSTATUS WaveRtRegisterNotificationEvent(_In_ PKEVENT Event);
    NTSTATUS WaveRtUnregisterNotificationEvent(_In_ PKEVENT Event);
    VOID     WaveRtGetPosition(_Out_ KSAUDIO_POSITION* Position);
    ULONG    WaveRtGetFifoBytes() const;

    // ASIO interface (PASSIVE_LEVEL, takes priority over WaveRT!)
    NTSTATUS AsioStart(
        _In_ const MR3_ASIO_START_IN* In,
        _In_ MR3_SHARED_HEADER* SharedHeader,
        _In_ PUCHAR SharedRing,
        _In_ ULONG  RingCapacity,
        _In_ PKEVENT UserEvent,
        _Out_ MR3_ASIO_START_OUT* Out
    );
    VOID     AsioStop();

    // DPC / completion callbacks (DISPATCH_LEVEL)
    static IO_COMPLETION_ROUTINE OutUrbCompletion;
    static IO_COMPLETION_ROUTINE FbUrbCompletion;
    static KDEFERRED_ROUTINE     OutRetryDpcRoutine;
    static KDEFERRED_ROUTINE     FbRetryDpcRoutine;
    static KDEFERRED_ROUTINE     ParkTimerDpcRoutine;

private:
    // Synchronous USB control / setup helpers (PASSIVE_LEVEL)
    NTSTATUS SubmitUrbSync(_In_ PURB Urb);
    NTSTATUS ConfigureDevice();
    NTSTATUS SelectPlaybackAlt(_In_ UCHAR AltSetting);
    NTSTATUS SetClockFrequency(_In_ ULONG ClockFreq);
    VOID     AbortPipesSync();

    // Pump start / stop (called under m_HardwareLock at PASSIVE_LEVEL)
    NTSTATUS StartUsbPumpLocked(
        _In_ UCHAR AltSetting,
        _In_ ULONG ClockFreq,
        _In_ ULONG FrameBytes,
        _In_ BOOLEAN IsDsd,
        _In_ ULONG NominalF,
        _In_ ULONG UrbPackets,
        _In_ ULONG UrbRing
    );
    VOID     StopUsbPumpLocked();

    // Fill & submit one OUT URB (called at PASSIVE_LEVEL on start or DISPATCH_LEVEL in completion)
    NTSTATUS PrepareAndSubmitOutSlot(_In_ MR3_URB_SLOT* Slot);
    NTSTATUS PrepareAndSubmitFbSlot(_In_ MR3_URB_SLOT* Slot);

    // WaveRT virtual parking timer helpers (under m_HardwareLock)
    VOID     StartWaveRtParkTimerLocked();
    VOID     StopWaveRtParkTimerLocked();

    // Static Q16.16 nominal feedback calculator (pure integer)
    static ULONG CalcNominalFeedbackF(_In_ ULONG SampleRate, _In_ BOOLEAN IsDsd);

private:
    PDEVICE_OBJECT          m_Fdo;
    PDEVICE_OBJECT          m_LowerDevice;
    USBD_HANDLE             m_UsbdHandle;
    PUSB_CONFIGURATION_DESCRIPTOR m_ConfigDesc;
    USBD_CONFIGURATION_HANDLE     m_ConfigHandle;
    USBD_PIPE_HANDLE        m_PipeOut;
    USBD_PIPE_HANDLE        m_PipeFb;

    KMUTEX                  m_HardwareLock;   // PASSIVE_LEVEL serialization for alt/clock/start/stop
    KSPIN_LOCK              m_StreamLock;     // DISPATCH_LEVEL lock for ring/WaveRT cursor & stats

    volatile LONG           m_HardwareReady;
    volatile LONG           m_Owner;          // MR3_OWNER_NONE / WAVERT / ASIO
    volatile LONG           m_PumpRunning;
    volatile LONG           m_InFlightOut;
    volatile LONG           m_InFlightFb;
    volatile LONG           m_ConsecOutErrors;
    volatile LONG           m_ConsecFbErrors;

    KEVENT                  m_OutDrainedEvent;
    KEVENT                  m_FbDrainedEvent;

    // Active pump parameters
    UCHAR                   m_ActiveAlt;
    ULONG                   m_ActiveClockFreq;
    ULONG                   m_ActiveFrameBytes;
    BOOLEAN                 m_ActiveIsDsd;
    ULONG                   m_NominalF;
    volatile LONG           m_FeedbackF;      // Q16.16 stereo frames / microframe
    ULONGLONG               m_PacingAcc;      // Q16.16 fractional accumulator (under m_StreamLock)
    ULONG                   m_ActiveUrbPackets;
    ULONG                   m_ActiveUrbRing;
    LONGLONG                m_QpcFreq;

    // Pre-allocated URB slots for active pump
    MR3_URB_SLOT            m_OutSlots[MR3_MAX_URB_RING];
    MR3_URB_SLOT            m_FbSlots[MR3_FB_RING_SLOTS];

    // Clients
    MR3_WAVERT_CLIENT       m_WaveRt;
    MR3_ASIO_CLIENT         m_Asio;

    // WaveRT virtual parking timer when preempted by ASIO
    KTIMER                  m_ParkTimer;
    KDPC                    m_ParkDpc;
    BOOLEAN                 m_ParkTimerActive;

    // Telemetry
    volatile LONGLONG       m_OutSubmits;
    volatile LONGLONG       m_OutCompletions;
    volatile LONGLONG       m_OutErrors;
    volatile LONGLONG       m_OutPacketErrors;
    volatile LONGLONG       m_FbCompletions;
    volatile LONGLONG       m_FbValidUpdates;
    volatile LONGLONG       m_AsioUnderruns;
    volatile LONGLONG       m_AsioPreemptCount;
    volatile LONG           m_RingFillBytes;
    volatile LONG           m_RingFillMinBytes;
    volatile LONG           m_RingFillMaxBytes;
};

// Global active engine accessor (protected by g_GlobalLock)
CMr3UsbEngine* Mr3AcquireGlobalEngine();
VOID           Mr3ReleaseGlobalEngine();

// PortCls miniport factory functions (implemented in wavert.cpp)
NTSTATUS Mr3CreateMiniportWaveRT(_Out_ PUNKNOWN* Unknown, _In_ CMr3UsbEngine* Engine);
NTSTATUS Mr3CreateMiniportTopology(_Out_ PUNKNOWN* Unknown);

#endif // MR3_DRIVER_H
