/*
 * wavert.cpp - PortCls WaveRT & Topology Miniports for MOONDROP MOONRIVER 3
 *
 * Exposes standard Windows PCM playback ("MOONRIVER 3" Speaker) via WaveRT
 * while delegating actual USB streaming to CMr3UsbEngine (with ASIO priority).
 */

#include "mr3_driver.h"

// Supported discrete PCM sample rates on MOONRIVER 3
static const ULONG g_SupportedRates[] = {
    44100, 48000, 88200, 96000, 176400, 192000, 352800, 384000
};

static BOOLEAN IsSupportedPcmRate(_In_ ULONG Rate)
{
    for (ULONG i = 0; i < RTL_NUMBER_OF(g_SupportedRates); i++) {
        if (g_SupportedRates[i] == Rate) return TRUE;
    }
    return FALSE;
}

static BOOLEAN ExtractPcmFormat(
    _In_  PKSDATAFORMAT DataFormat,
    _Out_ PULONG SampleRate,
    _Out_ PULONG BitsPerSample
)
{
    if (!DataFormat || DataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEX)) {
        return FALSE;
    }
    if (!IsEqualGUIDAligned(DataFormat->MajorFormat, KSDATAFORMAT_TYPE_AUDIO)) return FALSE;
    if (!IsEqualGUIDAligned(DataFormat->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) return FALSE;
    if (!IsEqualGUIDAligned(DataFormat->Specifier, KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)) return FALSE;

    const WAVEFORMATEX* wfx = &((const KSDATAFORMAT_WAVEFORMATEX*)DataFormat)->WaveFormatEx;
    if (wfx->nChannels != 2) return FALSE;
    if (!IsSupportedPcmRate(wfx->nSamplesPerSec)) return FALSE;

    if (wfx->wFormatTag == WAVE_FORMAT_PCM) {
        if (wfx->wBitsPerSample != 16 && wfx->wBitsPerSample != 24 && wfx->wBitsPerSample != 32) {
            return FALSE;
        }
    } else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        if (DataFormat->FormatSize < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE)) return FALSE;
        const WAVEFORMATEXTENSIBLE* wfxe = (const WAVEFORMATEXTENSIBLE*)wfx;
        if (!IsEqualGUIDAligned(wfxe->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) return FALSE;
        if (wfx->wBitsPerSample != 16 && wfx->wBitsPerSample != 24 && wfx->wBitsPerSample != 32) {
            return FALSE;
        }
    } else {
        return FALSE;
    }

    *SampleRate = wfx->nSamplesPerSec;
    *BitsPerSample = wfx->wBitsPerSample;
    return TRUE;
}

// ============================================================================
// WaveRT Filter Descriptors
// ============================================================================

static KSDATARANGE_AUDIO g_WaveRenderDataRanges[] = {
    // 32-bit integer PCM (preferred by Windows Audio Engine)
    {
        {
            sizeof(KSDATARANGE_AUDIO),
            0,
            0,
            0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        2,      // MaximumChannels
        32,     // MinimumBitsPerSample
        32,     // MaximumBitsPerSample
        44100,  // MinimumSampleFrequency
        384000  // MaximumSampleFrequency
    },
    // 24-bit integer PCM
    {
        {
            sizeof(KSDATARANGE_AUDIO),
            0,
            0,
            0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        2,
        24,
        24,
        44100,
        384000
    },
    // 16-bit integer PCM
    {
        {
            sizeof(KSDATARANGE_AUDIO),
            0,
            0,
            0,
            STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
            STATICGUIDOF(KSDATAFORMAT_SUBTYPE_PCM),
            STATICGUIDOF(KSDATAFORMAT_SPECIFIER_WAVEFORMATEX)
        },
        2,
        16,
        16,
        44100,
        384000
    }
};

static PKSDATARANGE g_WaveRenderDataRangePtrs[] = {
    (PKSDATARANGE)&g_WaveRenderDataRanges[0],
    (PKSDATARANGE)&g_WaveRenderDataRanges[1],
    (PKSDATARANGE)&g_WaveRenderDataRanges[2]
};

static KSDATARANGE g_WaveBridgeDataRanges[] = {
    {
        sizeof(KSDATARANGE),
        0,
        0,
        0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};

static PKSDATARANGE g_WaveBridgeDataRangePtrs[] = {
    &g_WaveBridgeDataRanges[0]
};

static PCPIN_DESCRIPTOR g_WavePins[] = {
    // MR3_WAVE_PIN_RENDER_SINK (0)
    {
        1, 1, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_WaveRenderDataRangePtrs),
            g_WaveRenderDataRangePtrs,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_SINK,
            &KSCATEGORY_AUDIO,
            NULL,
            0
        }
    },
    // MR3_WAVE_PIN_RENDER_BRIDGE (1)
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_WaveBridgeDataRangePtrs),
            g_WaveBridgeDataRangePtrs,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            NULL,
            0
        }
    }
};

static PCNODE_DESCRIPTOR g_WaveNodes[] = {
    {
        0,
        NULL,
        &KSNODETYPE_DAC,
        NULL
    }
};

static PCCONNECTION_DESCRIPTOR g_WaveConnections[] = {
    { PCFILTER_NODE, MR3_WAVE_PIN_RENDER_SINK,   0, 0 },
    { 0,             1,                          PCFILTER_NODE, MR3_WAVE_PIN_RENDER_BRIDGE }
};

static PCFILTER_DESCRIPTOR g_WaveFilterDescriptor = {
    0,
    NULL,
    sizeof(PCPIN_DESCRIPTOR),
    RTL_NUMBER_OF(g_WavePins),
    g_WavePins,
    sizeof(PCNODE_DESCRIPTOR),
    RTL_NUMBER_OF(g_WaveNodes),
    g_WaveNodes,
    RTL_NUMBER_OF(g_WaveConnections),
    g_WaveConnections,
    0,
    NULL
};

// ============================================================================
// CMr3MiniportWaveRTStream
// ============================================================================

class CMr3MiniportWaveRTStream : public IMiniportWaveRTStreamNotification, public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    CMr3MiniportWaveRTStream(_In_opt_ PUNKNOWN OuterUnknown, _In_ CMr3UsbEngine* Engine);
    virtual ~CMr3MiniportWaveRTStream();

    NTSTATUS Init(
        _In_ PPORTWAVERTSTREAM PortStream,
        _In_ ULONG SampleRate,
        _In_ ULONG BitsPerSample
    );

    IMP_IMiniportWaveRTStream;
    IMP_IMiniportWaveRTStreamNotification;

private:
    CMr3UsbEngine*    m_Engine;
    PPORTWAVERTSTREAM m_PortStream;
    ULONG             m_SampleRate;
    ULONG             m_BitsPerSample;
    ULONG             m_FrameBytes;
    PMDL              m_BufferMdl;
    PUCHAR            m_KernelBuf;
    ULONG             m_BufferSize;
    ULONG             m_NotificationCount;
    KSSTATE           m_State;
    PKEVENT           m_LocalEvents[MR3_MAX_NOTIFY_EVENTS];
    ULONG             m_LocalEventCount;
};

CMr3MiniportWaveRTStream::CMr3MiniportWaveRTStream(
    _In_opt_ PUNKNOWN OuterUnknown,
    _In_ CMr3UsbEngine* Engine
)
    : CUnknown(OuterUnknown),
      m_Engine(Engine),
      m_PortStream(NULL),
      m_SampleRate(48000),
      m_BitsPerSample(32),
      m_FrameBytes(8),
      m_BufferMdl(NULL),
      m_KernelBuf(NULL),
      m_BufferSize(0),
      m_NotificationCount(1),
      m_State(KSSTATE_STOP),
      m_LocalEventCount(0)
{
    RtlZeroMemory(m_LocalEvents, sizeof(m_LocalEvents));
}

CMr3MiniportWaveRTStream::~CMr3MiniportWaveRTStream()
{
    if (m_Engine) {
        m_Engine->WaveRtStop();
        for (ULONG i = 0; i < m_LocalEventCount; i++) {
            if (m_LocalEvents[i]) {
                m_Engine->WaveRtUnregisterNotificationEvent(m_LocalEvents[i]);
                m_LocalEvents[i] = NULL;
            }
        }
        m_LocalEventCount = 0;
        m_Engine->WaveRtUpdateBuffer(NULL, 0, 1);
    }

    if (m_BufferMdl && m_PortStream) {
        if (m_KernelBuf) {
            m_PortStream->UnmapAllocatedPages(m_KernelBuf, m_BufferMdl);
            m_KernelBuf = NULL;
        }
        m_PortStream->FreePagesFromMdl(m_BufferMdl);
        m_BufferMdl = NULL;
    }

    if (m_PortStream) {
        m_PortStream->Release();
        m_PortStream = NULL;
    }
}

STDMETHODIMP CMr3MiniportWaveRTStream::NonDelegatingQueryInterface(
    _In_ REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    if (!Object) return STATUS_INVALID_PARAMETER;
    *Object = NULL;

    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(PMINIPORTWAVERTSTREAM)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStream)) {
        *Object = (PVOID)(PMINIPORTWAVERTSTREAM)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRTStreamNotification)) {
        *Object = (PVOID)(PMINIPORTWAVERTSTREAMNOTIFICATION)this;
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    ((PUNKNOWN)(*Object))->AddRef();
    return STATUS_SUCCESS;
}

NTSTATUS CMr3MiniportWaveRTStream::Init(
    _In_ PPORTWAVERTSTREAM PortStream,
    _In_ ULONG SampleRate,
    _In_ ULONG BitsPerSample
)
{
    if (!PortStream || !m_Engine) return STATUS_INVALID_PARAMETER;
    m_PortStream = PortStream;
    m_PortStream->AddRef();
    m_SampleRate = SampleRate;
    m_BitsPerSample = BitsPerSample;
    m_FrameBytes = (BitsPerSample / 8U) * 2U;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::SetFormat(_In_ PKSDATAFORMAT DataFormat)
{
    ULONG rate = 0, bits = 0;
    if (!ExtractPcmFormat(DataFormat, &rate, &bits)) {
        return STATUS_NO_MATCH;
    }
    if (m_State == KSSTATE_RUN) {
        return STATUS_INVALID_DEVICE_STATE;
    }
    m_SampleRate = rate;
    m_BitsPerSample = bits;
    m_FrameBytes = (bits / 8U) * 2U;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::SetState(_In_ KSSTATE State)
{
    if (!m_Engine) return STATUS_DEVICE_NOT_READY;
    if (State == m_State) return STATUS_SUCCESS;

    NTSTATUS status = STATUS_SUCCESS;
    if (State == KSSTATE_RUN) {
        status = m_Engine->WaveRtStart(
            m_KernelBuf,
            m_BufferSize,
            m_SampleRate,
            m_BitsPerSample,
            m_NotificationCount
        );
    } else if (m_State == KSSTATE_RUN) {
        m_Engine->WaveRtStop();
    }

    if (NT_SUCCESS(status)) {
        m_State = State;
    }
    return status;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::GetPosition(_Out_ PKSAUDIO_POSITION Position)
{
    if (!Position) return STATUS_INVALID_PARAMETER;
    if (!m_Engine) {
        Position->PlayOffset = 0;
        Position->WriteOffset = 0;
        return STATUS_SUCCESS;
    }
    m_Engine->WaveRtGetPosition(Position);
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::AllocateBufferWithNotification(
    _In_  ULONG NotificationCount,
    _In_  ULONG RequestedSize,
    _Out_ PMDL* AudioBufferMdl,
    _Out_ ULONG* ActualSize,
    _Out_ ULONG* OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE* CacheType
)
{
    if (!AudioBufferMdl || !ActualSize || !OffsetFromFirstPage || !CacheType || !m_PortStream) {
        return STATUS_INVALID_PARAMETER;
    }
    if (RequestedSize == 0 || m_FrameBytes == 0) return STATUS_INVALID_PARAMETER;
    if (NotificationCount == 0) NotificationCount = 1;
    if (NotificationCount > 8) NotificationCount = 8;

    // Free any previous allocation
    if (m_BufferMdl) {
        FreeBufferWithNotification(m_BufferMdl, m_BufferSize);
    }

    ULONG align = m_FrameBytes * NotificationCount;
    ULONG size = RequestedSize;
    if (size < align) size = align;
    if (size > 4U * 1024U * 1024U) size = 4U * 1024U * 1024U;
    size = ((size + align - 1U) / align) * align;

    PHYSICAL_ADDRESS highAddr;
    highAddr.QuadPart = 0xFFFFFFFFFFFFFFFFULL;

    PMDL mdl = m_PortStream->AllocatePagesForMdl(highAddr, size);
    if (!mdl) return STATUS_INSUFFICIENT_RESOURCES;

    PUCHAR kva = (PUCHAR)m_PortStream->MapAllocatedPages(mdl, MmCached);
    if (!kva) {
        m_PortStream->FreePagesFromMdl(mdl);
        return STATUS_INSUFFICIENT_RESOURCES;
    }

    RtlZeroMemory(kva, size);

    m_BufferMdl = mdl;
    m_KernelBuf = kva;
    m_BufferSize = size;
    m_NotificationCount = NotificationCount;

    if (m_Engine) {
        m_Engine->WaveRtUpdateBuffer(m_KernelBuf, m_BufferSize, m_NotificationCount);
    }

    *AudioBufferMdl = mdl;
    *ActualSize = size;
    *OffsetFromFirstPage = 0;
    *CacheType = MmCached;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(VOID) CMr3MiniportWaveRTStream::FreeBufferWithNotification(
    _In_opt_ PMDL AudioBufferMdl,
    _In_ ULONG BufferSize
)
{
    UNREFERENCED_PARAMETER(BufferSize);

    if (m_Engine) {
        m_Engine->WaveRtStop();
        m_Engine->WaveRtUpdateBuffer(NULL, 0, 1);
    }
    m_State = KSSTATE_STOP;

    PMDL mdl = AudioBufferMdl ? AudioBufferMdl : m_BufferMdl;
    if (mdl && m_PortStream) {
        if (m_KernelBuf) {
            m_PortStream->UnmapAllocatedPages(m_KernelBuf, mdl);
            m_KernelBuf = NULL;
        }
        m_PortStream->FreePagesFromMdl(mdl);
    }
    m_BufferMdl = NULL;
    m_BufferSize = 0;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::AllocateAudioBuffer(
    _In_  ULONG RequestedSize,
    _Out_ PMDL* AudioBufferMdl,
    _Out_ ULONG* ActualSize,
    _Out_ ULONG* OffsetFromFirstPage,
    _Out_ MEMORY_CACHING_TYPE* CacheType
)
{
    return AllocateBufferWithNotification(
        1, RequestedSize, AudioBufferMdl, ActualSize, OffsetFromFirstPage, CacheType);
}

STDMETHODIMP_(VOID) CMr3MiniportWaveRTStream::FreeAudioBuffer(
    _In_opt_ PMDL AudioBufferMdl,
    _In_ ULONG BufferSize
)
{
    FreeBufferWithNotification(AudioBufferMdl, BufferSize);
}

STDMETHODIMP_(VOID) CMr3MiniportWaveRTStream::GetHWLatency(_Out_ KSRTAUDIO_HWLATENCY* hwLatency)
{
    if (!hwLatency) return;
    hwLatency->FifoSize = m_Engine ? m_Engine->WaveRtGetFifoBytes() : 1536;
    hwLatency->ChipsetDelay = 0;
    hwLatency->CodecDelay = 0;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::GetPositionRegister(_Out_ KSRTAUDIO_HWREGISTER* Register)
{
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::GetClockRegister(_Out_ KSRTAUDIO_HWREGISTER* Register)
{
    UNREFERENCED_PARAMETER(Register);
    return STATUS_NOT_SUPPORTED;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::RegisterNotificationEvent(_In_ PKEVENT NotificationEvent)
{
    if (!NotificationEvent || !m_Engine) return STATUS_INVALID_PARAMETER;
    NTSTATUS status = m_Engine->WaveRtRegisterNotificationEvent(NotificationEvent);
    if (NT_SUCCESS(status)) {
        BOOLEAN exists = FALSE;
        for (ULONG i = 0; i < m_LocalEventCount; i++) {
            if (m_LocalEvents[i] == NotificationEvent) { exists = TRUE; break; }
        }
        if (!exists && m_LocalEventCount < MR3_MAX_NOTIFY_EVENTS) {
            m_LocalEvents[m_LocalEventCount++] = NotificationEvent;
        }
    }
    return status;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRTStream::UnregisterNotificationEvent(_In_ PKEVENT NotificationEvent)
{
    if (!NotificationEvent || !m_Engine) return STATUS_INVALID_PARAMETER;
    for (ULONG i = 0; i < m_LocalEventCount; i++) {
        if (m_LocalEvents[i] == NotificationEvent) {
            for (ULONG j = i + 1; j < m_LocalEventCount; j++) {
                m_LocalEvents[j - 1] = m_LocalEvents[j];
            }
            m_LocalEventCount--;
            m_LocalEvents[m_LocalEventCount] = NULL;
            break;
        }
    }
    return m_Engine->WaveRtUnregisterNotificationEvent(NotificationEvent);
}

// ============================================================================
// CMr3MiniportWaveRT
// ============================================================================

class CMr3MiniportWaveRT : public IMiniportWaveRT, public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    CMr3MiniportWaveRT(_In_opt_ PUNKNOWN OuterUnknown, _In_ CMr3UsbEngine* Engine);
    virtual ~CMr3MiniportWaveRT();

    IMP_IMiniportWaveRT;

private:
    CMr3UsbEngine* m_Engine;
    PPORTWAVERT    m_Port;
};

CMr3MiniportWaveRT::CMr3MiniportWaveRT(_In_opt_ PUNKNOWN OuterUnknown, _In_ CMr3UsbEngine* Engine)
    : CUnknown(OuterUnknown),
      m_Engine(Engine),
      m_Port(NULL)
{
}

CMr3MiniportWaveRT::~CMr3MiniportWaveRT()
{
    if (m_Port) {
        m_Port->Release();
        m_Port = NULL;
    }
}

STDMETHODIMP CMr3MiniportWaveRT::NonDelegatingQueryInterface(
    _In_ REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    if (!Object) return STATUS_INVALID_PARAMETER;
    *Object = NULL;

    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(PMINIPORTWAVERT)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport)) {
        *Object = (PVOID)(PMINIPORT)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportWaveRT)) {
        *Object = (PVOID)(PMINIPORTWAVERT)this;
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    ((PUNKNOWN)(*Object))->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRT::Init(
    _In_ PUNKNOWN UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTWAVERT Port
)
{
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    if (!Port) return STATUS_INVALID_PARAMETER;
    m_Port = Port;
    m_Port->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRT::GetDescription(_Out_ PPCFILTER_DESCRIPTOR* Description)
{
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_WaveFilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRT::DataRangeIntersection(
    _In_ ULONG PinId,
    _In_ PKSDATARANGE ClientDataRange,
    _In_ PKSDATARANGE MyDataRange,
    _In_ ULONG OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG ResultantFormatLength
)
{
    UNREFERENCED_PARAMETER(MyDataRange);
    if (PinId != MR3_WAVE_PIN_RENDER_SINK) return STATUS_NO_MATCH;
    if (!ClientDataRange || !ResultantFormatLength) return STATUS_INVALID_PARAMETER;

    if (ClientDataRange->FormatSize < sizeof(KSDATARANGE_AUDIO)) return STATUS_NO_MATCH;
    if (!IsEqualGUIDAligned(ClientDataRange->MajorFormat, KSDATAFORMAT_TYPE_AUDIO) &&
        !IsEqualGUIDAligned(ClientDataRange->MajorFormat, KSDATAFORMAT_TYPE_WILDCARD)) {
        return STATUS_NO_MATCH;
    }
    if (!IsEqualGUIDAligned(ClientDataRange->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) &&
        !IsEqualGUIDAligned(ClientDataRange->SubFormat, KSDATAFORMAT_SUBTYPE_WILDCARD)) {
        return STATUS_NO_MATCH;
    }

    const KSDATARANGE_AUDIO* req = (const KSDATARANGE_AUDIO*)ClientDataRange;
    const KSDATARANGE_AUDIO* mine = (const KSDATARANGE_AUDIO*)MyDataRange;

    if (req->MaximumChannels < 2) return STATUS_NO_MATCH;

    ULONG minBits = (req->MinimumBitsPerSample > mine->MinimumBitsPerSample)
        ? req->MinimumBitsPerSample : mine->MinimumBitsPerSample;
    ULONG maxBits = (req->MaximumBitsPerSample < mine->MaximumBitsPerSample)
        ? req->MaximumBitsPerSample : mine->MaximumBitsPerSample;
    ULONG chosenBits = 0;
    if (32 >= minBits && 32 <= maxBits) chosenBits = 32;
    else if (24 >= minBits && 24 <= maxBits) chosenBits = 24;
    else if (16 >= minBits && 16 <= maxBits) chosenBits = 16;
    else return STATUS_NO_MATCH;

    ULONG minFreq = (req->MinimumSampleFrequency > mine->MinimumSampleFrequency)
        ? req->MinimumSampleFrequency : mine->MinimumSampleFrequency;
    ULONG maxFreq = (req->MaximumSampleFrequency < mine->MaximumSampleFrequency)
        ? req->MaximumSampleFrequency : mine->MaximumSampleFrequency;

    // Prefer 48000 Hz if allowed (standard Windows shared-mode rate), else highest supported in range
    ULONG chosenFreq = 0;
    if (48000 >= minFreq && 48000 <= maxFreq) {
        chosenFreq = 48000;
    } else {
        for (LONG i = (LONG)RTL_NUMBER_OF(g_SupportedRates) - 1; i >= 0; i--) {
            if (g_SupportedRates[i] >= minFreq && g_SupportedRates[i] <= maxFreq) {
                chosenFreq = g_SupportedRates[i];
                break;
            }
        }
    }
    if (chosenFreq == 0) return STATUS_NO_MATCH;

    *ResultantFormatLength = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    if (OutputBufferLength == 0) {
        return STATUS_BUFFER_OVERFLOW;
    }
    if (OutputBufferLength < sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE) || !ResultantFormat) {
        return STATUS_BUFFER_TOO_SMALL;
    }

    KSDATAFORMAT_WAVEFORMATEXTENSIBLE* out = (KSDATAFORMAT_WAVEFORMATEXTENSIBLE*)ResultantFormat;
    RtlZeroMemory(out, sizeof(*out));
    out->DataFormat.FormatSize = sizeof(KSDATAFORMAT_WAVEFORMATEXTENSIBLE);
    out->DataFormat.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    out->DataFormat.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    out->DataFormat.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;

    out->WaveFormatExt.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    out->WaveFormatExt.Format.nChannels = 2;
    out->WaveFormatExt.Format.nSamplesPerSec = chosenFreq;
    out->WaveFormatExt.Format.wBitsPerSample = (WORD)chosenBits;
    out->WaveFormatExt.Format.nBlockAlign = (WORD)(2U * (chosenBits / 8U));
    out->WaveFormatExt.Format.nAvgBytesPerSec = chosenFreq * out->WaveFormatExt.Format.nBlockAlign;
    out->WaveFormatExt.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    out->WaveFormatExt.Samples.wValidBitsPerSample = (WORD)chosenBits;
    out->WaveFormatExt.dwChannelMask = KSAUDIO_SPEAKER_STEREO;
    out->WaveFormatExt.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;

    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRT::NewStream(
    _Out_ PMINIPORTWAVERTSTREAM* Stream,
    _In_  PPORTWAVERTSTREAM PortStream,
    _In_  ULONG Pin,
    _In_  BOOLEAN Capture,
    _In_  PKSDATAFORMAT DataFormat
)
{
    if (!Stream || !PortStream || Capture || Pin != MR3_WAVE_PIN_RENDER_SINK) {
        return STATUS_INVALID_PARAMETER;
    }
    *Stream = NULL;

    ULONG rate = 0, bits = 0;
    if (!ExtractPcmFormat(DataFormat, &rate, &bits)) {
        return STATUS_NO_MATCH;
    }

    CMr3MiniportWaveRTStream* obj = new CMr3MiniportWaveRTStream(NULL, m_Engine);
    if (!obj) return STATUS_INSUFFICIENT_RESOURCES;

    obj->AddRef();
    NTSTATUS status = obj->Init(PortStream, rate, bits);
    if (!NT_SUCCESS(status)) {
        obj->Release();
        return status;
    }

    *Stream = (PMINIPORTWAVERTSTREAM)obj;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportWaveRT::GetDeviceDescription(_Out_ PDEVICE_DESCRIPTION DeviceDescription)
{
    if (!DeviceDescription) return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(DeviceDescription, sizeof(DEVICE_DESCRIPTION));
    DeviceDescription->Version = DEVICE_DESCRIPTION_VERSION;
    DeviceDescription->Master = TRUE;
    DeviceDescription->ScatterGather = TRUE;
    DeviceDescription->Dma32BitAddresses = TRUE;
    DeviceDescription->Dma64BitAddresses = TRUE;
    DeviceDescription->InterfaceType = Internal;
    DeviceDescription->MaximumLength = 0xFFFFFFFF;
    return STATUS_SUCCESS;
}

// ============================================================================
// Topology Miniport (Speaker Endpoint + KSPROPERTY_JACK_DESCRIPTION)
// ============================================================================

static NTSTATUS PropertyHandlerJackDescription(
    _In_ PPCPROPERTY_REQUEST PropertyRequest
)
{
    if (!PropertyRequest) return STATUS_INVALID_PARAMETER;

    // Only pin MR3_TOPO_PIN_LINEOUT_DEST (1) is an external speaker jack
    ULONG pinId = (ULONG)-1;
    if (PropertyRequest->InstanceSize >= sizeof(ULONG) && PropertyRequest->Instance) {
        pinId = *(PULONG)PropertyRequest->Instance;
    }
    if (pinId != MR3_TOPO_PIN_LINEOUT_DEST) {
        return STATUS_INVALID_PARAMETER;
    }

    if (PropertyRequest->Verb & KSPROPERTY_TYPE_BASICSUPPORT) {
        if (PropertyRequest->ValueSize >= sizeof(ULONG) && PropertyRequest->Value) {
            *(PULONG)PropertyRequest->Value = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT;
            PropertyRequest->ValueSize = sizeof(ULONG);
            return STATUS_SUCCESS;
        }
        PropertyRequest->ValueSize = sizeof(ULONG);
        return STATUS_BUFFER_OVERFLOW;
    }

    if (!(PropertyRequest->Verb & KSPROPERTY_TYPE_GET)) {
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION) {
        ULONG needed = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION);
        if (PropertyRequest->ValueSize == 0) {
            PropertyRequest->ValueSize = needed;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (PropertyRequest->ValueSize < needed || !PropertyRequest->Value) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)PropertyRequest->Value;
        mi->Size = needed;
        mi->Count = 1;

        KSJACK_DESCRIPTION* jd = (KSJACK_DESCRIPTION*)(mi + 1);
        RtlZeroMemory(jd, sizeof(*jd));
        jd->ChannelMapping = KSAUDIO_SPEAKER_STEREO;
        jd->Color = 0x00000000;
        jd->ConnectionType = eConnType3Point5mm;
        jd->GeoLocation = eGeoLocFront;
        jd->GenLocation = eGenLocPrimaryBox;
        jd->PortConnection = ePortConnJack;
        jd->IsConnected = TRUE;

        PropertyRequest->ValueSize = needed;
        return STATUS_SUCCESS;
    }

    if (PropertyRequest->PropertyItem->Id == KSPROPERTY_JACK_DESCRIPTION2) {
        ULONG needed = sizeof(KSMULTIPLE_ITEM) + sizeof(KSJACK_DESCRIPTION2);
        if (PropertyRequest->ValueSize == 0) {
            PropertyRequest->ValueSize = needed;
            return STATUS_BUFFER_OVERFLOW;
        }
        if (PropertyRequest->ValueSize < needed || !PropertyRequest->Value) {
            return STATUS_BUFFER_TOO_SMALL;
        }
        PKSMULTIPLE_ITEM mi = (PKSMULTIPLE_ITEM)PropertyRequest->Value;
        mi->Size = needed;
        mi->Count = 1;

        KSJACK_DESCRIPTION2* jd2 = (KSJACK_DESCRIPTION2*)(mi + 1);
        RtlZeroMemory(jd2, sizeof(*jd2));
        jd2->DeviceStateInfo = 0;
        jd2->JackCapabilities = 0;

        PropertyRequest->ValueSize = needed;
        return STATUS_SUCCESS;
    }

    return STATUS_INVALID_DEVICE_REQUEST;
}

static PCPROPERTY_ITEM g_TopoFilterProperties[] = {
    {
        &KSPROPSETID_Jack,
        KSPROPERTY_JACK_DESCRIPTION,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandlerJackDescription
    },
    {
        &KSPROPSETID_Jack,
        KSPROPERTY_JACK_DESCRIPTION2,
        KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_BASICSUPPORT,
        PropertyHandlerJackDescription
    }
};

DEFINE_PCAUTOMATION_TABLE_PROP(g_TopoFilterAutomation, g_TopoFilterProperties);

static KSDATARANGE g_TopoBridgeRanges[] = {
    {
        sizeof(KSDATARANGE),
        0,
        0,
        0,
        STATICGUIDOF(KSDATAFORMAT_TYPE_AUDIO),
        STATICGUIDOF(KSDATAFORMAT_SUBTYPE_ANALOG),
        STATICGUIDOF(KSDATAFORMAT_SPECIFIER_NONE)
    }
};

static PKSDATARANGE g_TopoBridgeRangePtrs[] = {
    &g_TopoBridgeRanges[0]
};

static PCPIN_DESCRIPTOR g_TopoPins[] = {
    // MR3_TOPO_PIN_WAVEOUT_SOURCE (0)
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_TopoBridgeRangePtrs),
            g_TopoBridgeRangePtrs,
            KSPIN_DATAFLOW_IN,
            KSPIN_COMMUNICATION_NONE,
            &KSCATEGORY_AUDIO,
            NULL,
            0
        }
    },
    // MR3_TOPO_PIN_LINEOUT_DEST (1)
    {
        0, 0, 0,
        NULL,
        {
            0, NULL,
            0, NULL,
            RTL_NUMBER_OF(g_TopoBridgeRangePtrs),
            g_TopoBridgeRangePtrs,
            KSPIN_DATAFLOW_OUT,
            KSPIN_COMMUNICATION_NONE,
            &KSNODETYPE_SPEAKER,
            NULL,
            0
        }
    }
};

static PCCONNECTION_DESCRIPTOR g_TopoConnections[] = {
    { PCFILTER_NODE, MR3_TOPO_PIN_WAVEOUT_SOURCE, PCFILTER_NODE, MR3_TOPO_PIN_LINEOUT_DEST }
};

static PCFILTER_DESCRIPTOR g_TopoFilterDescriptor = {
    0,
    &g_TopoFilterAutomation,
    sizeof(PCPIN_DESCRIPTOR),
    RTL_NUMBER_OF(g_TopoPins),
    g_TopoPins,
    0,
    0,
    NULL,
    RTL_NUMBER_OF(g_TopoConnections),
    g_TopoConnections,
    0,
    NULL
};

class CMr3MiniportTopology : public IMiniportTopology, public CUnknown
{
public:
    DECLARE_STD_UNKNOWN();

    CMr3MiniportTopology(_In_opt_ PUNKNOWN OuterUnknown);
    virtual ~CMr3MiniportTopology();

    IMP_IMiniportTopology;

private:
    PPORTTOPOLOGY m_Port;
};

CMr3MiniportTopology::CMr3MiniportTopology(_In_opt_ PUNKNOWN OuterUnknown)
    : CUnknown(OuterUnknown),
      m_Port(NULL)
{
}

CMr3MiniportTopology::~CMr3MiniportTopology()
{
    if (m_Port) {
        m_Port->Release();
        m_Port = NULL;
    }
}

STDMETHODIMP CMr3MiniportTopology::NonDelegatingQueryInterface(
    _In_ REFIID Interface,
    _COM_Outptr_ PVOID* Object
)
{
    if (!Object) return STATUS_INVALID_PARAMETER;
    *Object = NULL;

    if (IsEqualGUIDAligned(Interface, IID_IUnknown)) {
        *Object = (PVOID)(PUNKNOWN)(PMINIPORTTOPOLOGY)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniport)) {
        *Object = (PVOID)(PMINIPORT)this;
    } else if (IsEqualGUIDAligned(Interface, IID_IMiniportTopology)) {
        *Object = (PVOID)(PMINIPORTTOPOLOGY)this;
    } else {
        return STATUS_INVALID_PARAMETER;
    }

    ((PUNKNOWN)(*Object))->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportTopology::Init(
    _In_ PUNKNOWN UnknownAdapter,
    _In_ PRESOURCELIST ResourceList,
    _In_ PPORTTOPOLOGY Port
)
{
    UNREFERENCED_PARAMETER(UnknownAdapter);
    UNREFERENCED_PARAMETER(ResourceList);
    if (!Port) return STATUS_INVALID_PARAMETER;
    m_Port = Port;
    m_Port->AddRef();
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportTopology::GetDescription(_Out_ PPCFILTER_DESCRIPTOR* Description)
{
    if (!Description) return STATUS_INVALID_PARAMETER;
    *Description = &g_TopoFilterDescriptor;
    return STATUS_SUCCESS;
}

STDMETHODIMP_(NTSTATUS) CMr3MiniportTopology::DataRangeIntersection(
    _In_ ULONG PinId,
    _In_ PKSDATARANGE DataRange,
    _In_ PKSDATARANGE MatchingDataRange,
    _In_ ULONG OutputBufferLength,
    _Out_writes_bytes_to_opt_(OutputBufferLength, *ResultantFormatLength) PVOID ResultantFormat,
    _Out_ PULONG ResultantFormatLength
)
{
    UNREFERENCED_PARAMETER(PinId);
    UNREFERENCED_PARAMETER(DataRange);
    UNREFERENCED_PARAMETER(MatchingDataRange);
    UNREFERENCED_PARAMETER(OutputBufferLength);
    UNREFERENCED_PARAMETER(ResultantFormat);
    UNREFERENCED_PARAMETER(ResultantFormatLength);
    return STATUS_NOT_IMPLEMENTED;
}

// ============================================================================
// Factory helpers
// ============================================================================

NTSTATUS Mr3CreateMiniportWaveRT(_Out_ PUNKNOWN* Unknown, _In_ CMr3UsbEngine* Engine)
{
    if (!Unknown || !Engine) return STATUS_INVALID_PARAMETER;
    CMr3MiniportWaveRT* obj = new CMr3MiniportWaveRT(NULL, Engine);
    if (!obj) return STATUS_INSUFFICIENT_RESOURCES;
    obj->AddRef();
    *Unknown = (PUNKNOWN)(PMINIPORTWAVERT)obj;
    return STATUS_SUCCESS;
}

NTSTATUS Mr3CreateMiniportTopology(_Out_ PUNKNOWN* Unknown)
{
    if (!Unknown) return STATUS_INVALID_PARAMETER;
    CMr3MiniportTopology* obj = new CMr3MiniportTopology(NULL);
    if (!obj) return STATUS_INSUFFICIENT_RESOURCES;
    obj->AddRef();
    *Unknown = (PUNKNOWN)(PMINIPORTTOPOLOGY)obj;
    return STATUS_SUCCESS;
}
