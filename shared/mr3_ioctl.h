/*
 * mr3_ioctl.h - Shared kernel/user ABI for MOONDROP MOONRIVER 3 Unified Audio Driver
 *
 * Single kernel driver (mr3audio.sys) provides:
 *   1. Standard Windows WaveRT PCM playback ("MOONRIVER 3" Speaker)
 *   2. Ultra-low-latency kernel-DPC ASIO (PCM 16/24/32-bit + Native DSD64/128/256)
 *   3. Automatic ASIO-priority arbitration (ASIO preempts WaveRT and restores it on stop)
 *
 * License: MIT
 */

#ifndef MR3_IOCTL_H
#define MR3_IOCTL_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <windows.h>
#include <winioctl.h>
#include <stdint.h>
#endif

#define MR3_ABI_VERSION          1

#define MR3_KERNEL_DEVICE_NAME   L"\\Device\\MoonRiver3Asio"
#define MR3_DOS_DEVICE_NAME      L"\\DosDevices\\MoonRiver3Asio"
#define MR3_USER_DEVICE_PATH     L"\\\\.\\MoonRiver3Asio"

#define FILE_DEVICE_MR3_AUDIO    0x835DU

#define IOCTL_MR3_GET_CAPS       CTL_CODE(FILE_DEVICE_MR3_AUDIO, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_MR3_ASIO_MAP       CTL_CODE(FILE_DEVICE_MR3_AUDIO, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MR3_ASIO_UNMAP     CTL_CODE(FILE_DEVICE_MR3_AUDIO, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MR3_ASIO_START     CTL_CODE(FILE_DEVICE_MR3_AUDIO, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MR3_ASIO_STOP      CTL_CODE(FILE_DEVICE_MR3_AUDIO, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS | FILE_WRITE_ACCESS)
#define IOCTL_MR3_GET_STATS      CTL_CODE(FILE_DEVICE_MR3_AUDIO, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

// Stream ownership states
#define MR3_OWNER_NONE           0
#define MR3_OWNER_WAVERT         1
#define MR3_OWNER_ASIO           2

// Shared memory layout sizes
// Header occupies the first 4096 bytes (1 page), followed by ring payload.
// Payload capacity is always a multiple of 24 bytes (LCM of 4, 6, 8 byte frames).
#define MR3_SHARED_HEADER_SIZE   4096U
#define MR3_SHARED_RING_CAPACITY (256U * 1024U - 16U) // 262128 bytes (divisible by 24: 262128 / 24 = 10922)
#define MR3_SHARED_TOTAL_SIZE    (MR3_SHARED_HEADER_SIZE + 256U * 1024U) // 260 KB page-aligned (65 pages)

// Hardware limits
#define MR3_MIN_URB_PACKETS      8U   // High-Speed bInterval=1 requires multiple of 8 microframes (1 ms)
#define MR3_MAX_URB_PACKETS      40U
#define MR3_DEFAULT_URB_PACKETS  8U
#define MR3_MIN_URB_RING         2U
#define MR3_MAX_URB_RING         16U
#define MR3_DEFAULT_URB_RING     3U   // 3 ms in-flight USB hardware pipeline at DISPATCH_LEVEL!

#pragma pack(push, 8)

typedef struct _MR3_CAPS {
    ULONG AbiVersion;
    ULONG HardwareReady;
    ULONG CurrentOwner;         // MR3_OWNER_*
    ULONG WaveRtActive;         // 1 if Windows WaveRT stream is in KSSTATE_RUN
    ULONG DefaultUrbPackets;
    ULONG DefaultUrbRing;
    ULONG MaxPacketSize;
    ULONG Reserved;
} MR3_CAPS;

typedef struct _MR3_MAP_OUT {
    ULONGLONG UserAddress;      // Mapped user-mode VA of MR3_SHARED_HEADER
    ULONG     TotalBytes;
    ULONG     HeaderBytes;
    ULONG     RingCapacity;     // Usable ring bytes (multiple of 24)
    ULONG     Reserved;
} MR3_MAP_OUT;

typedef struct _MR3_ASIO_START_IN {
    ULONG     IsDsd;            // 0 = PCM, 1 = Native DSD (alt 4 RAW_DATA)
    ULONG     SampleRate;       // PCM Hz (44100..384000) or DSD bit rate (2822400/5644800/11289600)
    ULONG     PcmBits;          // 16, 24, or 32 (ignored if IsDsd != 0)
    ULONG     AsioBufferSamples;// ASIO bufferSize in samples (or DSD bits)
    ULONG     AsioBlockBytes;   // Wire bytes per ASIO buffer
    ULONG     UrbPackets;       // Microframes per OUT URB (multiple of 8, default 8 = 1 ms)
    ULONG     UrbRing;          // Number of in-flight OUT URBs (2..16, default 3)
    ULONG     NotifyThresholdBytes; // Signal user event when ring fill <= this (or free >= block)
    ULONGLONG UserEventHandle;  // Win32 auto-reset Event HANDLE for low-latency notification
} MR3_ASIO_START_IN;

typedef struct _MR3_ASIO_START_OUT {
    ULONG     EffectiveUrbPackets;
    ULONG     EffectiveUrbRing;
    ULONG     NominalFeedbackF; // Q16.16 stereo frames per microframe
    ULONG     WireLatencySamples; // Estimated kernel USB pipeline latency in ASIO samples
} MR3_ASIO_START_OUT;

typedef struct _MR3_STATS {
    ULONG     CurrentOwner;
    ULONG     WaveRtActive;
    ULONG     WaveRtPreempted;
    ULONG     ActiveAltSetting;
    ULONG     ActiveClockFreq;
    ULONG     UrbPackets;
    ULONG     UrbRing;
    ULONG     FeedbackF;
    ULONGLONG OutSubmits;
    ULONGLONG OutCompletions;
    ULONGLONG OutErrors;
    ULONGLONG OutPacketErrors;
    ULONGLONG FbCompletions;
    ULONGLONG FbValidUpdates;
    ULONGLONG AsioUnderruns;
    ULONGLONG AsioPreemptCount;
    ULONG     RingFillBytes;
    ULONG     RingFillMinBytes;
    ULONG     RingFillMaxBytes;
    ULONG     Reserved;
} MR3_STATS;

// Shared memory header mapped directly between mr3audio.sys and moonriver3_asio.dll.
// Single-producer (user-mode ASIO) / single-consumer (kernel DPC) lock-free ring.
typedef struct _MR3_SHARED_HEADER {
    ULONG     Magic;            // 'MR3S' = 0x5333524D
    ULONG     AbiVersion;
    ULONG     RingCapacity;     // Exact usable ring size in bytes (multiple of 24)
    ULONG     FrameBytes;       // Wire bytes per stereo frame (4, 6, or 8)

    // Producer-written (user mode) — byte offset in [0, RingCapacity)
    volatile LONG  WritePos;
    volatile LONG  Pad0;

    // Consumer-written (kernel DPC) — byte offset in [0, RingCapacity)
    volatile LONG  ReadPos;
    volatile LONG  Active;

    // Kernel-written real-time telemetry (updated atomically at DISPATCH_LEVEL)
    volatile LONG  FeedbackF;
    volatile LONG  Underruns;
    volatile LONG  UsbErrors;
    volatile LONG  PacketErrors;

    volatile LONGLONG SamplePosition;   // Hardware-consumed ASIO samples (or DSD bits)
    volatile LONGLONG LastDpcQpc;       // KeQueryPerformanceCounter at last OUT URB completion
    volatile LONGLONG QpcFrequency;     // Performance counter frequency (Hz)

    volatile LONGLONG OutSubmits;
    volatile LONGLONG OutCompletions;
    volatile LONGLONG FbUpdates;
    volatile LONG     RingFillBytes;
    volatile LONG     RingFillMinBytes;
    volatile LONG     RingFillMaxBytes;
    volatile LONG     NotifySignals;
} MR3_SHARED_HEADER;

#define MR3_SHARED_MAGIC 0x5333524DU

#pragma pack(pop)

#endif // MR3_IOCTL_H
