// dawn_asio.cpp - MOONDROP MOONRIVER 3 Native DSD ASIO Driver
// Author: B5-Software (original Dawn Pro 2 driver)
// MoonRiver 3 unified kernel-DPC + low-latency ASIO engine: project contributors
// License: MIT License
//
// Primary transport : Unified kernel driver mr3audio.sys (\\.\MoonRiver3Asio)
//                     DISPATCH_LEVEL USB ISO pump + zero-copy shared memory ring
//                     + simultaneous Windows WaveRT PCM (with ASIO priority).
// Fallback transport: libusbK KISO (when mr3audio.sys is not bound).
//
// Native DSD64/128/256 (UAC2 alt 4 RAW_DATA) and PCM 16/24/32-bit (44.1-384 kHz).

#include "dawn_asio.h"
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <math.h>
#include <mmsystem.h>
#include <avrt.h>

// ---- MoonRiver 3 constants -------------------------------------------------
#define MR3_VID             0x35D8
#define MR3_PID             0x43DA
#define MR3_IF_PLAYBACK     3     // bInterfaceNumber of AudioStreaming OUT
#define MR3_IF_AC           2     // bInterfaceNumber of AudioControl
#define MR3_CLOCK_ID        1     // playback Clock Source Entity ID
#define MR3_EP_OUT          0x07
#define MR3_EP_FB           0x83
#define MR3_MAXPKT          776
#define MR3_FB_PACKETS      8     // bInterval=4 -> 1 ms/packet -> 8 ms/URB
#define MR3_K_MAX_URB_PKTS  40
#define MR3_K_MAX_RING      16

#define MR3_DRIVER_NAME     "MOONDROP MOONRIVER 3 ASIO"
#define MR3_CLSID_STR       "{7C4E9A2B-43DA-4D6F-9B18-6A1F2E3C5D70}"
#define MR3_REG_KEY         "Software\\MOONDROP MOONRIVER 3 ASIO"
#define MR3_LOG_NAME        "moonriver3_asio.log"

// ASIO 2.3 message selectors & time flags
#define MR3_kAsioSelectorSupported 1
#define MR3_kAsioSupportsTimeInfo  7
#define MR3_kSystemTimeValid       1
#define MR3_kSamplePositionValid   2
#define MR3_kSampleRateValid       4
#define MR3_kSpeedValid            8

static LONG g_serverLocks = 0;
static HINSTANCE g_hInstance = NULL;

// ---------------------------------------------------------------------------
// Registry / small format helpers
// ---------------------------------------------------------------------------

static DWORD D2RegGet(const char *name, DWORD def)
{
    HKEY hk;
    DWORD v = def, sz = sizeof(DWORD), type = 0;
    if (RegOpenKeyExA(HKEY_CURRENT_USER, MR3_REG_KEY, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        if (RegQueryValueExA(hk, name, NULL, &type, (LPBYTE)&v, &sz) != ERROR_SUCCESS ||
            type != REG_DWORD) {
            v = def;
        }
        RegCloseKey(hk);
    }
    return v;
}

static int MR3ClampInt(const char *name, int def, int lo, int hi)
{
    int v = (int)D2RegGet(name, (DWORD)def);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return v;
}

static int MR3GetUrbPackets()
{
    int v = MR3ClampInt("UrbPackets", 8, 8, MR3_K_MAX_URB_PKTS);
    return ((v + 7) / 8) * 8;
}

static int MR3GetRingCount(bool kernelMode)
{
    // With USBD_START_ISO_TRANSFER_ASAP the USB stack chains URBs back-to-back
    // in the controller ring. Kernel DPC uses 3 x 1 ms in-flight; user-mode
    // libusbK defaults to 4 x 1 ms for extra OS scheduling-jitter headroom.
    // (Override via HKCU\...\UrbRing, range 2..MR3_K_MAX_RING.)
    int def = kernelMode ? (int)MR3_DEFAULT_URB_RING : 4;
    return MR3ClampInt("UrbRing", def, 2, MR3_K_MAX_RING);
}

static int MR3GetLeadFrames()
{
    return MR3ClampInt("LeadFrames", 3, 1, 16);
}

static int MR3GetJitterMs(bool kernelMode)
{
    // Just-in-time ring: 1 ms jitter margin on kernel DPC, 2 ms on user-mode
    // libusbK to absorb occasional host/OS stalls without underrun.
    int def = kernelMode ? 1 : 2;
    return MR3ClampInt("JitterMs", def, 0, 50);
}

static inline bool MR3IsDsdRate(ASIOSampleRate r)
{
    return r >= 2822400.0;
}

static int MR3GetPcmFormat()
{
    DWORD f = D2RegGet("PcmFormat", 0);
    if (f == 16 || f == 24 || f == 32) return (int)f;
    DWORD alt = D2RegGet("PcmAlt", 0);
    if (alt == 1) return 16;
    if (alt == 2) return 24;
    if (alt == 3) return 32;
    if (D2RegGet("PcmMode", 0) == 1) return 16;
    return 32;
}

static int MR3PreferredBuffer(ASIOSampleRate rate, bool dsd, bool kernelMode)
{
    if (dsd) {
        double targetSec = kernelMode ? 0.0015 : 0.002;
        long v = (long)(rate * targetSec + 0.5);
        v = ((v + 63) / 64) * 64;
        if (v < 1024) v = 1024;
        if (v > 65536) v = 65536;
        return (int)v;
    }
    (void)kernelMode;
    // ~1.33 ms ASIO buffer at each sample rate (verified all PCM formats/rates).
    if (rate <= 48000.0) return 64;
    if (rate <= 96000.0) return 128;
    if (rate <= 192000.0) return 256;
    return 512;
}

static inline size_t MR3RoundUp(size_t v, size_t a)
{
    return ((v + a - 1) / a) * a;
}

static long MR3EstimateQueueSamples(bool kernelMode, bool dsd, ASIOSampleRate rate, long bufferSize)
{
    int pcmFormat = MR3GetPcmFormat();
    int np = MR3GetUrbPackets();
    int ring = MR3GetRingCount(kernelMode);
    int jitterMs = MR3GetJitterMs(kernelMode);
    size_t frameBytes = dsd ? 8 : (size_t)((pcmFormat / 8) * 2);
    double bytesPerMs = (dsd ? (rate / 4.0) : (rate * (double)frameBytes)) / 1000.0;
    (void)kernelMode;
    (void)bufferSize;
    // Both backends now keep a just-in-time ring: steady-state target is
    // max(one URB, JitterMs) plus the in-flight USB pipeline (ring * URB).
    size_t urbBytes = (size_t)ceil(bytesPerMs * ((double)np / 8.0)) + (size_t)np;
    size_t jitter = (size_t)ceil(bytesPerMs * (double)jitterMs);
    size_t target = (urbBytes > jitter) ? urbBytes : jitter;
    size_t queue = target + (size_t)ring * urbBytes;
    return dsd ? (long)(queue * 4) : (long)(queue / frameBytes);
}

// Fast interleaving helper (splits wraparound into at most 2 contiguous runs)
static void MR3PackToRing(
    BYTE *ringData,
    size_t ringCap,
    size_t &ringTail,
    const BYTE *L,
    const BYTE *R,
    bool dsd,
    int pcmFormat,
    long bufferSize,
    bool swapLR,
    bool revBits,
    const BYTE *revTable
)
{
    const BYTE *srcL = swapLR ? R : L;
    const BYTE *srcR = swapLR ? L : R;

    if (dsd) {
        const size_t nFrames = (size_t)(bufferSize / 32);
        size_t f = 0;
        while (f < nFrames) {
            if (ringTail >= ringCap) ringTail = 0;
            size_t run = (ringCap - ringTail) / 8;
            if (run == 0) { ringTail = 0; continue; }
            if (run > nFrames - f) run = nFrames - f;
            BYTE *dst = ringData + ringTail;
            const BYTE *ls = srcL + f * 4;
            const BYTE *rs = srcR + f * 4;
            if (revBits) {
                for (size_t i = 0; i < run; i++) {
                    dst[0] = revTable[ls[0]]; dst[1] = revTable[ls[1]];
                    dst[2] = revTable[ls[2]]; dst[3] = revTable[ls[3]];
                    dst[4] = revTable[rs[0]]; dst[5] = revTable[rs[1]];
                    dst[6] = revTable[rs[2]]; dst[7] = revTable[rs[3]];
                    dst += 8; ls += 4; rs += 4;
                }
            } else {
                const uint32_t *pL = (const uint32_t *)ls;
                const uint32_t *pR = (const uint32_t *)rs;
                uint32_t *d32 = (uint32_t *)dst;
                for (size_t i = 0; i < run; i++) {
                    d32[0] = pL[i];
                    d32[1] = pR[i];
                    d32 += 2;
                }
            }
            ringTail += run * 8;
            if (ringTail == ringCap) ringTail = 0;
            f += run;
        }
    } else if (pcmFormat == 16) {
        const size_t nFrames = (size_t)bufferSize;
        size_t f = 0;
        while (f < nFrames) {
            if (ringTail >= ringCap) ringTail = 0;
            size_t run = (ringCap - ringTail) / 4;
            if (run == 0) { ringTail = 0; continue; }
            if (run > nFrames - f) run = nFrames - f;
            uint16_t *dst = (uint16_t *)(ringData + ringTail);
            const uint16_t *pL = ((const uint16_t *)srcL) + f;
            const uint16_t *pR = ((const uint16_t *)srcR) + f;
            for (size_t i = 0; i < run; i++) {
                dst[0] = pL[i];
                dst[1] = pR[i];
                dst += 2;
            }
            ringTail += run * 4;
            if (ringTail == ringCap) ringTail = 0;
            f += run;
        }
    } else if (pcmFormat == 24) {
        const size_t nFrames = (size_t)bufferSize;
        size_t f = 0;
        while (f < nFrames) {
            if (ringTail >= ringCap) ringTail = 0;
            size_t run = (ringCap - ringTail) / 6;
            if (run == 0) { ringTail = 0; continue; }
            if (run > nFrames - f) run = nFrames - f;
            BYTE *dst = ringData + ringTail;
            const BYTE *ls = srcL + f * 3;
            const BYTE *rs = srcR + f * 3;
            for (size_t i = 0; i < run; i++) {
                dst[0] = ls[0]; dst[1] = ls[1]; dst[2] = ls[2];
                dst[3] = rs[0]; dst[4] = rs[1]; dst[5] = rs[2];
                dst += 6; ls += 3; rs += 3;
            }
            ringTail += run * 6;
            if (ringTail == ringCap) ringTail = 0;
            f += run;
        }
    } else {
        const size_t nFrames = (size_t)bufferSize;
        size_t f = 0;
        while (f < nFrames) {
            if (ringTail >= ringCap) ringTail = 0;
            size_t run = (ringCap - ringTail) / 8;
            if (run == 0) { ringTail = 0; continue; }
            if (run > nFrames - f) run = nFrames - f;
            uint32_t *dst = (uint32_t *)(ringData + ringTail);
            const uint32_t *pL = ((const uint32_t *)srcL) + f;
            const uint32_t *pR = ((const uint32_t *)srcR) + f;
            for (size_t i = 0; i < run; i++) {
                dst[0] = pL[i];
                dst[1] = pR[i];
                dst += 2;
            }
            ringTail += run * 8;
            if (ringTail == ringCap) ringTail = 0;
            f += run;
        }
    }
}

// ---------------------------------------------------------------------------
// Lock-free Asynchronous Logging (ZERO disk I/O on the real-time audio thread)
// ---------------------------------------------------------------------------

static void MR3GetLocalStamp(char *buf, size_t len)
{
    SYSTEMTIME st;
    GetLocalTime(&st);
    snprintf(buf, len, "%04u-%02u-%02u %02u:%02u:%02u.%03u",
             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
}

void CMoonRiver3Asio::DrainLogQueue()
{
    if (!m_log) return;
    bool wrote = false;
    while (true) {
        LONG head = m_logHead;
        LONG tail = InterlockedCompareExchange(&m_logTail, 0, 0);
        if (head == tail) break;
        MemoryBarrier();
        fputs(m_logRing[head % MR3_LOG_QUEUE_SLOTS], m_log);
        InterlockedExchange(&m_logHead, (head + 1) % MR3_LOG_QUEUE_SLOTS);
        wrote = true;
    }
    if (wrote) fflush(m_log);
}

DWORD WINAPI CMoonRiver3Asio::LogThreadProc(LPVOID lpParam)
{
    CMoonRiver3Asio *self = (CMoonRiver3Asio *)lpParam;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (InterlockedCompareExchange(&self->m_logStop, 0, 0) == 0) {
        WaitForSingleObject(self->m_hLogEvent, 250);
        self->DrainLogQueue();
    }
    self->DrainLogQueue();
    return 0;
}

void CMoonRiver3Asio::OpenLog()
{
    if (m_log) return;
    if (D2RegGet("EnableLog", 0) == 0) return;
    char tempPath[MAX_PATH];
    DWORD tlen = GetTempPathA(MAX_PATH, tempPath);
    if (tlen == 0 || tlen >= MAX_PATH - 40) return;
    char logPath[MAX_PATH];
    snprintf(logPath, sizeof(logPath), "%s%s", tempPath, MR3_LOG_NAME);

    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (GetFileAttributesExA(logPath, GetFileExInfoStandard, &fad)) {
        ULONGLONG size = ((ULONGLONG)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (size > 4ull * 1024ull * 1024ull) {
            char oldPath[MAX_PATH + 8];
            snprintf(oldPath, sizeof(oldPath), "%s.old", logPath);
            DeleteFileA(oldPath);
            MoveFileExA(logPath, oldPath, MOVEFILE_REPLACE_EXISTING);
        }
    }
    m_log = fopen(logPath, "a");
    if (m_log) {
        m_logHead = 0;
        m_logTail = 0;
        m_logStop = 0;
        m_hLogEvent = CreateEventA(NULL, FALSE, FALSE, NULL);
        if (m_hLogEvent) {
            m_hLogThread = CreateThread(NULL, 0, LogThreadProc, this, 0, NULL);
        }
        char stamp[40];
        MR3GetLocalStamp(stamp, sizeof(stamp));
        Log("===== session %s pid=%lu build=%s =====\n",
            stamp, (unsigned long)GetCurrentProcessId(), __DATE__ " " __TIME__);
    }
}

void CMoonRiver3Asio::CloseLog()
{
    if (m_hLogThread) {
        InterlockedExchange(&m_logStop, 1);
        if (m_hLogEvent) SetEvent(m_hLogEvent);
        WaitForSingleObject(m_hLogThread, 2000);
        CloseHandle(m_hLogThread);
        m_hLogThread = NULL;
    }
    if (m_hLogEvent) {
        CloseHandle(m_hLogEvent);
        m_hLogEvent = NULL;
    }
    DrainLogQueue();
    if (m_log) {
        fclose(m_log);
        m_log = NULL;
    }
}

void CMoonRiver3Asio::Log(const char *fmt, ...)
{
    if (!m_log) return;
    char line[MR3_LOG_LINE_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    line[sizeof(line) - 1] = 0;

    if (!m_hLogThread) {
        fputs(line, m_log);
        fflush(m_log);
        return;
    }

    LONG tail = InterlockedCompareExchange(&m_logTail, 0, 0);
    LONG next = (tail + 1) % MR3_LOG_QUEUE_SLOTS;
    LONG head = InterlockedCompareExchange(&m_logHead, 0, 0);
    if (next == head) {
        // Queue full: drop line rather than blocking the real-time audio thread!
        return;
    }
    memcpy(m_logRing[tail], line, sizeof(line));
    MemoryBarrier();
    InterlockedExchange(&m_logTail, next);
    if (m_hLogEvent) SetEvent(m_hLogEvent);
}

void CMoonRiver3Asio::SetError(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(m_lastError, sizeof(m_lastError), fmt, ap);
    va_end(ap);
    m_lastError[sizeof(m_lastError) - 1] = 0;
}

uint64_t CMoonRiver3Asio::QpcToNanoseconds(LONGLONG qpc) const
{
    if (m_qpcFreq <= 0 || qpc <= 0) return 0;
    uint64_t uq = (uint64_t)qpc;
    uint64_t uf = (uint64_t)m_qpcFreq;
    uint64_t sec = uq / uf;
    uint64_t rem = uq % uf;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / uf;
}

void CMoonRiver3Asio::InvokeHostCallback(long bufIdx, LONGLONG samplePos, LONGLONG qpcNow)
{
    if (m_hostSupportsTimeInfo && m_callbacks && m_callbacks->bufferSwitchTimeInfo) {
        ASIOTime timeInfo;
        memset(&timeInfo, 0, sizeof(timeInfo));
        uint64_t ns = QpcToNanoseconds(qpcNow);
        uint64_t sp = (samplePos > 0) ? (uint64_t)samplePos : 0ULL;
        timeInfo.timeInfo.speed = 1.0;
        timeInfo.timeInfo.systemTime.lo = (unsigned long)(ns & 0xFFFFFFFFULL);
        timeInfo.timeInfo.systemTime.hi = (unsigned long)(ns >> 32);
        timeInfo.timeInfo.samplePosition.lo = (unsigned long)(sp & 0xFFFFFFFFULL);
        timeInfo.timeInfo.samplePosition.hi = (unsigned long)(sp >> 32);
        timeInfo.timeInfo.sampleRate = m_sampleRate;
        timeInfo.timeInfo.flags = MR3_kSystemTimeValid | MR3_kSamplePositionValid |
                                  MR3_kSampleRateValid | MR3_kSpeedValid;
        m_callbacks->bufferSwitchTimeInfo(&timeInfo, bufIdx, ASIOTrue);
    } else if (m_callbacks && m_callbacks->bufferSwitch) {
        m_callbacks->bufferSwitch(bufIdx, ASIOTrue);
    }
}

// ---------------------------------------------------------------------------
// COM plumbing
// ---------------------------------------------------------------------------

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_hInstance = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

STDAPI DllCanUnloadNow(void)
{
    return (g_serverLocks == 0) ? S_OK : S_FALSE;
}

STDAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    *ppv = NULL;
    if (IsEqualCLSID(rclsid, CLSID_MoonRiver3Asio)) {
        CMoonRiver3ClassFactory *pFactory = new CMoonRiver3ClassFactory();
        if (!pFactory) return E_OUTOFMEMORY;
        HRESULT hr = pFactory->QueryInterface(riid, ppv);
        pFactory->Release();
        return hr;
    }
    return CLASS_E_CLASSNOTAVAILABLE;
}

static LONG RegSetString(HKEY root, const char *subKey, const char *valueName, const char *value)
{
    HKEY hk = NULL;
    LONG r = RegCreateKeyExA(root, subKey, 0, NULL, 0, KEY_WRITE, NULL, &hk, NULL);
    if (r != ERROR_SUCCESS) return r;
    r = RegSetValueExA(hk, valueName, 0, REG_SZ, (const BYTE *)value,
                       (DWORD)strlen(value) + 1);
    RegCloseKey(hk);
    return r;
}

STDAPI DllRegisterServer(void)
{
    char modulePath[MAX_PATH];
    if (!GetModuleFileNameA(g_hInstance, modulePath, MAX_PATH)) return E_FAIL;

    char subKey[256];
    LONG firstError = ERROR_SUCCESS;
    LONG r;

    snprintf(subKey, sizeof(subKey), "CLSID\\%s", MR3_CLSID_STR);
    r = RegSetString(HKEY_CLASSES_ROOT, subKey, NULL, MR3_DRIVER_NAME);
    if (r != ERROR_SUCCESS && firstError == ERROR_SUCCESS) firstError = r;

    snprintf(subKey, sizeof(subKey), "CLSID\\%s\\InprocServer32", MR3_CLSID_STR);
    r = RegSetString(HKEY_CLASSES_ROOT, subKey, NULL, modulePath);
    if (r != ERROR_SUCCESS && firstError == ERROR_SUCCESS) firstError = r;
    r = RegSetString(HKEY_CLASSES_ROOT, subKey, "ThreadingModel", "Both");
    if (r != ERROR_SUCCESS && firstError == ERROR_SUCCESS) firstError = r;

    static const HKEY roots[2] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };
    for (int i = 0; i < 2; i++) {
        snprintf(subKey, sizeof(subKey), "SOFTWARE\\ASIO\\%s", MR3_DRIVER_NAME);
        r = RegSetString(roots[i], subKey, "CLSID", MR3_CLSID_STR);
        if (r != ERROR_SUCCESS && firstError == ERROR_SUCCESS) firstError = r;
        r = RegSetString(roots[i], subKey, "Description", MR3_DRIVER_NAME);
        if (r != ERROR_SUCCESS && firstError == ERROR_SUCCESS) firstError = r;
    }

    return (firstError == ERROR_SUCCESS) ? S_OK : HRESULT_FROM_WIN32(firstError);
}

STDAPI DllUnregisterServer(void)
{
    char subKey[256];
    HKEY roots[2] = { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER };

    snprintf(subKey, sizeof(subKey), "CLSID\\%s\\InprocServer32", MR3_CLSID_STR);
    RegDeleteKeyA(HKEY_CLASSES_ROOT, subKey);
    snprintf(subKey, sizeof(subKey), "CLSID\\%s", MR3_CLSID_STR);
    RegDeleteKeyA(HKEY_CLASSES_ROOT, subKey);

    for (int i = 0; i < 2; i++) {
        snprintf(subKey, sizeof(subKey), "SOFTWARE\\ASIO\\%s", MR3_DRIVER_NAME);
        RegDeleteKeyA(roots[i], subKey);
    }
    return S_OK;
}

// ---------------------------------------------------------------------------
// Class factory
// ---------------------------------------------------------------------------

STDMETHODIMP CMoonRiver3ClassFactory::QueryInterface(REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IClassFactory)) {
        *ppv = static_cast<IClassFactory *>(this);
        AddRef();
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) CMoonRiver3ClassFactory::AddRef()
{
    return InterlockedIncrement(&m_refCount);
}

STDMETHODIMP_(ULONG) CMoonRiver3ClassFactory::Release()
{
    ULONG count = InterlockedDecrement(&m_refCount);
    if (count == 0) delete this;
    return count;
}

STDMETHODIMP CMoonRiver3ClassFactory::CreateInstance(IUnknown *pUnkOuter, REFIID riid, void **ppv)
{
    if (pUnkOuter) return CLASS_E_NOAGGREGATION;
    if (!ppv) return E_POINTER;
    *ppv = NULL;

    CMoonRiver3Asio *pDriver = new CMoonRiver3Asio();
    if (!pDriver) return E_OUTOFMEMORY;
    HRESULT hr = pDriver->QueryInterface(riid, ppv);
    pDriver->Release();
    return hr;
}

STDMETHODIMP CMoonRiver3ClassFactory::LockServer(BOOL fLock)
{
    if (fLock) InterlockedIncrement(&g_serverLocks);
    else InterlockedDecrement(&g_serverLocks);
    return S_OK;
}

// ---------------------------------------------------------------------------
// Driver object
// ---------------------------------------------------------------------------

CMoonRiver3Asio::CMoonRiver3Asio()
    : m_refCount(1),
      m_hwnd(NULL),
      m_active(false),
      m_isDSD(false),
      m_hostSupportsTimeInfo(false),
      m_sampleRate(48000.0),
      m_bufferSize(0),
      m_callbacks(NULL),
      m_bufferInfos(NULL),
      m_bufferIndex(0),
      m_samplePos(0),
      m_qpcFreq(10000000LL),
      m_useKernel(false),
      m_hKernelDev(INVALID_HANDLE_VALUE),
      m_sharedHdr(NULL),
      m_sharedRing(NULL),
      m_sharedRingCap(0),
      m_hKernelNotifyEvent(NULL),
      m_hLib(NULL),
      m_pLstK_Init(NULL),
      m_pLstK_FindByVidPid(NULL),
      m_pLstK_Free(NULL),
      m_pUsbK_Init(NULL),
      m_pUsbK_Free(NULL),
      m_pUsbK_SetAltInterface(NULL),
      m_pUsbK_ControlTransfer(NULL),
      m_pUsbK_IsoReadPipe(NULL),
      m_pUsbK_IsoWritePipe(NULL),
      m_pUsbK_GetCurrentFrameNumber(NULL),
      m_pUsbK_GetOverlappedResult(NULL),
      m_pUsbK_AbortPipe(NULL),
      m_pIsoK_Init(NULL),
      m_pIsoK_ReUse(NULL),
      m_pIsoK_SetPacket(NULL),
      m_pIsoK_Free(NULL),
      m_kList(NULL),
      m_kUsb(NULL),
      m_deviceOpen(false),
      m_glitchCount(0),
      m_underrunCount(0),
      m_softwareLatencySamples(0),
      m_adaptiveExtraBytes(0),
      m_log(NULL),
      m_hLogThread(NULL),
      m_hLogEvent(NULL),
      m_logStop(0),
      m_logHead(0),
      m_logTail(0),
      m_hThread(NULL),
      m_hStopEvent(NULL),
      m_streamThreadId(0)
{
    LARGE_INTEGER f;
    if (QueryPerformanceFrequency(&f) && f.QuadPart > 0) {
        m_qpcFreq = f.QuadPart;
    }
    m_lastError[0] = 0;
    memset(m_channelBuffers, 0, sizeof(m_channelBuffers));
    memset(m_logRing, 0, sizeof(m_logRing));
    InterlockedIncrement(&g_serverLocks);
}

CMoonRiver3Asio::~CMoonRiver3Asio()
{
    stop();
    disposeBuffers();
    CloseDevice();
    CloseLog();
    UnloadLibusbK();
    InterlockedDecrement(&g_serverLocks);
}

STDMETHODIMP CMoonRiver3Asio::QueryInterface(REFIID riid, void **ppv)
{
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IASIO) ||
        IsEqualIID(riid, CLSID_MoonRiver3Asio)) {
        *ppv = static_cast<IASIO *>(this);
        AddRef();
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) CMoonRiver3Asio::AddRef()
{
    return InterlockedIncrement(&m_refCount);
}

STDMETHODIMP_(ULONG) CMoonRiver3Asio::Release()
{
    ULONG count = InterlockedDecrement(&m_refCount);
    if (count == 0) delete this;
    return count;
}

// ---------------------------------------------------------------------------
// Primary Backend: Unified Kernel Driver (mr3audio.sys via \\.\MoonRiver3Asio)
// ---------------------------------------------------------------------------

bool CMoonRiver3Asio::OpenKernelDevice()
{
    if (m_hKernelDev != INVALID_HANDLE_VALUE) return true;

    HANDLE h = CreateFileW(
        MR3_USER_DEVICE_PATH,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        0,
        NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    MR3_CAPS caps;
    memset(&caps, 0, sizeof(caps));
    DWORD ret = 0;
    if (!DeviceIoControl(h, IOCTL_MR3_GET_CAPS, NULL, 0, &caps, sizeof(caps), &ret, NULL) ||
        ret < sizeof(caps) || caps.AbiVersion != MR3_ABI_VERSION || caps.HardwareReady == 0) {
        Log("openKernel: device present but not ready (abi=%lu ready=%lu err=%lu)\n",
            caps.AbiVersion, caps.HardwareReady, GetLastError());
        CloseHandle(h);
        return false;
    }

    MR3_MAP_OUT mapOut;
    memset(&mapOut, 0, sizeof(mapOut));
    ret = 0;
    if (!DeviceIoControl(h, IOCTL_MR3_ASIO_MAP, NULL, 0, &mapOut, sizeof(mapOut), &ret, NULL) ||
        ret < sizeof(mapOut) || mapOut.UserAddress == 0 || mapOut.RingCapacity < 4096) {
        Log("openKernel: IOCTL_MR3_ASIO_MAP failed (err=%lu)\n", GetLastError());
        CloseHandle(h);
        return false;
    }

    HANDLE hEvt = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!hEvt) {
        DeviceIoControl(h, IOCTL_MR3_ASIO_UNMAP, NULL, 0, NULL, 0, &ret, NULL);
        CloseHandle(h);
        return false;
    }

    m_hKernelDev = h;
    m_sharedHdr = (MR3_SHARED_HEADER *)(ULONG_PTR)mapOut.UserAddress;
    m_sharedRing = ((BYTE *)(ULONG_PTR)mapOut.UserAddress) + mapOut.HeaderBytes;
    m_sharedRingCap = mapOut.RingCapacity;
    m_hKernelNotifyEvent = hEvt;
    m_useKernel = true;
    m_deviceOpen = true;
    m_lastError[0] = 0;

    Log("open: MOONRIVER 3 unified kernel driver opened (ringCap=%lu owner=%lu waveRt=%lu)\n",
        m_sharedRingCap, caps.CurrentOwner, caps.WaveRtActive);
    return true;
}

void CMoonRiver3Asio::CloseKernelDevice()
{
    if (m_hKernelDev != INVALID_HANDLE_VALUE) {
        DWORD ret = 0;
        DeviceIoControl(m_hKernelDev, IOCTL_MR3_ASIO_STOP, NULL, 0, NULL, 0, &ret, NULL);
        DeviceIoControl(m_hKernelDev, IOCTL_MR3_ASIO_UNMAP, NULL, 0, NULL, 0, &ret, NULL);
        CloseHandle(m_hKernelDev);
        m_hKernelDev = INVALID_HANDLE_VALUE;
    }
    if (m_hKernelNotifyEvent) {
        CloseHandle(m_hKernelNotifyEvent);
        m_hKernelNotifyEvent = NULL;
    }
    m_sharedHdr = NULL;
    m_sharedRing = NULL;
    m_sharedRingCap = 0;
    m_useKernel = false;
}

// ---------------------------------------------------------------------------
// Fallback Backend: libusbK
// ---------------------------------------------------------------------------

bool CMoonRiver3Asio::LoadLibusbK()
{
    if (m_hLib) return true;

    char path[MAX_PATH] = {0};
    if (g_hInstance) GetModuleFileNameA(g_hInstance, path, MAX_PATH);
    char *slash = strrchr(path, '\\');
    if (slash) {
        slash[1] = 0;
        size_t n = strlen(path);
        if (n + 12 < MAX_PATH) strcpy(path + n, "libusbK.dll");
        m_hLib = LoadLibraryA(path);
    }
    if (!m_hLib) m_hLib = LoadLibraryA("libusbK.dll");
    if (!m_hLib) return false;

#define MR3_RESOLVE(fn) \
    m_p##fn = (PFN_##fn)GetProcAddress(m_hLib, #fn); \
    if (!m_p##fn) { UnloadLibusbK(); return false; }

    MR3_RESOLVE(LstK_Init)
    MR3_RESOLVE(LstK_FindByVidPid)
    MR3_RESOLVE(LstK_Free)
    MR3_RESOLVE(UsbK_Init)
    MR3_RESOLVE(UsbK_Free)
    MR3_RESOLVE(UsbK_SetAltInterface)
    MR3_RESOLVE(UsbK_ControlTransfer)
    MR3_RESOLVE(UsbK_IsoReadPipe)
    MR3_RESOLVE(UsbK_IsoWritePipe)
    MR3_RESOLVE(UsbK_GetCurrentFrameNumber)
    MR3_RESOLVE(UsbK_GetOverlappedResult)
    MR3_RESOLVE(UsbK_AbortPipe)
    MR3_RESOLVE(IsoK_Init)
    MR3_RESOLVE(IsoK_ReUse)
    MR3_RESOLVE(IsoK_SetPacket)
    MR3_RESOLVE(IsoK_Free)

#undef MR3_RESOLVE
    return true;
}

void CMoonRiver3Asio::UnloadLibusbK()
{
    m_pLstK_Init = NULL;
    m_pLstK_FindByVidPid = NULL;
    m_pLstK_Free = NULL;
    m_pUsbK_Init = NULL;
    m_pUsbK_Free = NULL;
    m_pUsbK_SetAltInterface = NULL;
    m_pUsbK_ControlTransfer = NULL;
    m_pUsbK_IsoReadPipe = NULL;
    m_pUsbK_IsoWritePipe = NULL;
    m_pUsbK_GetCurrentFrameNumber = NULL;
    m_pUsbK_GetOverlappedResult = NULL;
    m_pUsbK_AbortPipe = NULL;
    m_pIsoK_Init = NULL;
    m_pIsoK_ReUse = NULL;
    m_pIsoK_SetPacket = NULL;
    m_pIsoK_Free = NULL;
    if (m_hLib) { FreeLibrary(m_hLib); m_hLib = NULL; }
}

bool CMoonRiver3Asio::OpenDevice()
{
    if (m_deviceOpen) return true;

    // 1. Prefer unified kernel driver mr3audio.sys (supports PCM + ASIO priority!)
    if (OpenKernelDevice()) {
        return true;
    }

    // 2. Fallback to libusbK if mr3audio.sys is not bound
    if (!LoadLibusbK()) {
        SetError("MOONRIVER 3 driver not found (neither mr3audio.sys nor libusbK.dll).");
        Log("open: neither mr3audio.sys nor libusbK.dll available\n");
        return false;
    }

    KLST_HANDLE list = NULL;
    if (!m_pLstK_Init(&list, 0)) {
        SetError("libusbK LstK_Init failed (error %lu).", GetLastError());
        Log("open: LstK_Init failed err=%lu\n", GetLastError());
        return false;
    }

    KLST_DEVINFO_HANDLE info = NULL;
    if (!m_pLstK_FindByVidPid(list, MR3_VID, MR3_PID, &info)) {
        m_pLstK_Free(list);
        SetError("MOONRIVER 3 device not found. Install mr3audio.sys (recommended) or bind MI_02 to libusbK.");
        Log("open: no mr3audio.sys or libusbK device 35D8:43DA\n");
        return false;
    }

    KUSB_HANDLE h = NULL;
    if (!m_pUsbK_Init(&h, info)) {
        DWORD err = GetLastError();
        m_pLstK_Free(list);
        SetError("libusbK UsbK_Init failed (error %lu).", err);
        Log("open: UsbK_Init failed err=%lu\n", err);
        return false;
    }

    m_kList = list;
    m_kUsb = h;
    m_useKernel = false;
    m_deviceOpen = true;
    m_lastError[0] = 0;
    Log("open: MOONRIVER 3 libusbK fallback device opened\n");
    return true;
}

void CMoonRiver3Asio::CloseDevice()
{
    CloseKernelDevice();
    if (m_kUsb) { m_pUsbK_Free(m_kUsb); m_kUsb = NULL; }
    if (m_kList) { m_pLstK_Free(m_kList); m_kList = NULL; }
    m_deviceOpen = false;
}

bool CMoonRiver3Asio::SetPlaybackAlt(UCHAR alt)
{
    if (!m_kUsb) return false;
    BOOL ok = m_pUsbK_SetAltInterface(m_kUsb, MR3_IF_PLAYBACK, FALSE, alt);
    if (!ok) ok = m_pUsbK_SetAltInterface(m_kUsb, MR3_IF_PLAYBACK, TRUE, alt);
    return ok == TRUE;
}

bool CMoonRiver3Asio::SetSampleFrequency(ULONG freq)
{
    if (!m_kUsb) return false;
    MR3_SETUP_PACKET pkt;
    pkt.RequestType = 0x21;
    pkt.Request = 0x01;
    pkt.Value = 0x0100;
    pkt.Index = (MR3_CLOCK_ID << 8) | MR3_IF_AC;
    pkt.Length = 4;

    ULONG value = freq;
    UINT transferred = 0;
    SetLastError(0);
    BOOL ok = m_pUsbK_ControlTransfer(m_kUsb, pkt, (PUCHAR)&value, 4, &transferred, NULL);
    if (!ok || transferred != 4) {
        Log("clock SET_CUR freq=%lu ok=%d xfer=%u err=%lu\n",
            freq, (int)ok, transferred, GetLastError());
    }
    return ok == TRUE;
}

// ===========================================================================
// Primary Streaming Loop: Zero-Copy Kernel-DPC Direct Mode
// ===========================================================================

void CMoonRiver3Asio::StreamLoopKernel()
{
    timeBeginPeriod(1);
    DWORD mmTaskIndex = 0;
    HANDLE hAvrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmTaskIndex);
    if (hAvrt) {
        AvSetMmThreadPriority(hAvrt, AVRT_PRIORITY_CRITICAL);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }

    const bool dsd = m_isDSD;
    const int pcmFormat = MR3GetPcmFormat();
    const size_t frameBytes = dsd ? 8 : (size_t)((pcmFormat / 8) * 2);
    const ULONG rate = (ULONG)(m_sampleRate + 0.5);
    const int np = MR3GetUrbPackets();
    const int urbRing = MR3GetRingCount(true);
    const int jitterMs = MR3GetJitterMs(true);

    const bool revBits = dsd && (D2RegGet("DsdRev", 0) != 0);
    const bool swapLR = dsd ? (D2RegGet("DsdSwap", 0) != 0) : (D2RegGet("PcmSwap", 0) != 0);

    BYTE revTable[256];
    for (int i = 0; i < 256; i++) {
        BYTE b = (BYTE)i;
        b = (BYTE)(((b & 0xF0) >> 4) | ((b & 0x0F) << 4));
        b = (BYTE)(((b & 0xCC) >> 2) | ((b & 0x33) << 2));
        b = (BYTE)(((b & 0xAA) >> 1) | ((b & 0x55) << 1));
        revTable[i] = b;
    }

    const size_t blockOut = dsd ? ((size_t)m_bufferSize / 32) * 8
                                : (size_t)m_bufferSize * frameBytes;
    const double wireBytesPerSec = dsd ? (m_sampleRate / 4.0)
                                       : (m_sampleRate * (double)frameBytes);
    const double bytesPerMs = wireBytesPerSec / 1000.0;
    const size_t urbBytes = (size_t)ceil(bytesPerMs * ((double)np / 8.0));
    const size_t jitterBytes = (size_t)ceil(bytesPerMs * (double)jitterMs);

    // Just-in-time steady-state ring target: keep minimal margin ahead of kernel DPC
    // (enough for 1 URB or JitterMs, NEVER double-buffering an entire huge host block).
    const size_t targetFill = (urbBytes > jitterBytes) ? urbBytes : jitterBytes;
    const size_t ringCap = (size_t)m_sharedRingCap;

    // Reset ring cursors before prefill (kernel pump not started yet)
    m_sharedHdr->WritePos = 0;
    m_sharedHdr->ReadPos = 0;
    MemoryBarrier();

    size_t localWritePos = 0;
    LONGLONG cbMaxTicks = 0;
    unsigned long long cbCalls = 0, cbSlowCallbacks = 0;

    auto currentFill = [&]() -> size_t {
        LONG r = InterlockedCompareExchange(&m_sharedHdr->ReadPos, 0, 0);
        if (r < 0 || (size_t)r >= ringCap) r = 0;
        size_t rp = (size_t)r;
        return (localWritePos >= rp) ? (localWritePos - rp) : (ringCap - rp + localWritePos);
    };

    auto pullBlock = [&](bool trackMetrics) -> bool {
        if (!m_callbacks || (!m_callbacks->bufferSwitch && !m_callbacks->bufferSwitchTimeInfo)) return false;
        if (!m_channelBuffers[0][m_bufferIndex] || !m_channelBuffers[1][m_bufferIndex]) return false;
        if (WaitForSingleObject(m_hStopEvent, 0) != WAIT_TIMEOUT) return false;
        if (blockOut == 0) return false;

        size_t fill = currentFill();
        if (fill + blockOut + frameBytes >= ringCap) return false;

        const BYTE *L = (const BYTE *)m_channelBuffers[0][m_bufferIndex];
        const BYTE *R = (const BYTE *)m_channelBuffers[1][m_bufferIndex];

        LARGE_INTEGER cbStart, cbEnd;
        QueryPerformanceCounter(&cbStart);
        LONGLONG curPos = InterlockedCompareExchange64(&m_samplePos, 0, 0);
        InvokeHostCallback(m_bufferIndex, curPos, cbStart.QuadPart);
        m_bufferIndex ^= 1;
        InterlockedExchangeAdd64(&m_samplePos, (LONGLONG)m_bufferSize);

        MR3PackToRing(m_sharedRing, ringCap, localWritePos, L, R,
                      dsd, pcmFormat, m_bufferSize, swapLR, revBits, revTable);
        MemoryBarrier();
        InterlockedExchange(&m_sharedHdr->WritePos, (LONG)localWritePos);

        QueryPerformanceCounter(&cbEnd);
        if (trackMetrics) {
            LONGLONG cbTicks = cbEnd.QuadPart - cbStart.QuadPart;
            cbCalls++;
            if (cbTicks > cbMaxTicks) cbMaxTicks = cbTicks;
            if (m_qpcFreq > 0 && cbTicks * 1000 > m_qpcFreq) {
                cbSlowCallbacks++;
                if (cbSlowCallbacks <= 20) {
                    char stamp[40];
                    MR3GetLocalStamp(stamp, sizeof(stamp));
                    Log("cbSlow: local=%s us=%lld\n", stamp,
                        (long long)((cbTicks * 1000000LL) / m_qpcFreq));
                }
            }
        }
        return true;
    };

    // Prefill: kernel synchronously consumes `urbRing` URBs on IOCTL_MR3_ASIO_START,
    // leaving `targetFill` bytes in the ring for immediate zero-underrun steady state.
    const size_t initialPrefill = (size_t)urbRing * urbBytes + targetFill;
    for (int g = 0; currentFill() < initialPrefill && g < 4096; g++) {
        if (!pullBlock(false)) break;
    }

    ResetEvent(m_hKernelNotifyEvent);

    MR3_ASIO_START_IN startIn;
    memset(&startIn, 0, sizeof(startIn));
    startIn.IsDsd = dsd ? 1U : 0U;
    startIn.SampleRate = rate;
    startIn.PcmBits = (ULONG)pcmFormat;
    startIn.AsioBufferSamples = (ULONG)m_bufferSize;
    startIn.AsioBlockBytes = (ULONG)blockOut;
    startIn.UrbPackets = (ULONG)np;
    startIn.UrbRing = (ULONG)urbRing;
    startIn.NotifyThresholdBytes = (ULONG)targetFill;
    startIn.UserEventHandle = (ULONGLONG)(ULONG_PTR)m_hKernelNotifyEvent;

    MR3_ASIO_START_OUT startOut;
    memset(&startOut, 0, sizeof(startOut));
    DWORD retBytes = 0;
    BOOL started = DeviceIoControl(
        m_hKernelDev,
        IOCTL_MR3_ASIO_START,
        &startIn, sizeof(startIn),
        &startOut, sizeof(startOut),
        &retBytes,
        NULL
    );

    if (!started) {
        DWORD err = GetLastError();
        SetError("Kernel ASIO start failed (error %lu).", err);
        Log("kernelStart FAILED err=%lu dsd=%d rate=%lu pcm=%d\n", err, dsd ? 1 : 0, rate, pcmFormat);
        if (hAvrt) AvRevertMmThreadCharacteristics(hAvrt);
        timeEndPeriod(1);
        return;
    }

    {
        char stamp[40];
        MR3GetLocalStamp(stamp, sizeof(stamp));
        Log("streamStart: mode=kernel local=%s dsd=%d rate=%lu pcm=%d buf=%ld "
            "np=%lu ring=%lu target=%llu prefill=%llu nomF=%lu wireLat=%lu\n",
            stamp, dsd ? 1 : 0, rate, pcmFormat, (long)m_bufferSize,
            startOut.EffectiveUrbPackets, startOut.EffectiveUrbRing,
            (unsigned long long)targetFill, (unsigned long long)initialPrefill,
            startOut.NominalFeedbackF, startOut.WireLatencySamples);
    }

    LARGE_INTEGER qpcStart;
    QueryPerformanceCounter(&qpcStart);
    LONGLONG lastSummaryTick = 0;
    HANDLE waitHandles[2] = { m_hStopEvent, m_hKernelNotifyEvent };

    // Steady-state loop: ZERO IOCTLs, pure shared-memory + kernel event!
    while (true) {
        int guard = 0;
        while (currentFill() < targetFill && guard++ < 64) {
            if (!pullBlock(true)) break;
        }

        DWORD w = WaitForMultipleObjects(2, waitHandles, FALSE, 10);
        if (w == WAIT_OBJECT_0) {
            break;
        }

        // Top up right after waking from kernel DPC notification
        guard = 0;
        while (currentFill() < targetFill && guard++ < 64) {
            if (!pullBlock(true)) break;
        }

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        LONGLONG elapsed = now.QuadPart - qpcStart.QuadPart;
        if (m_qpcFreq > 0 && elapsed - lastSummaryTick >= m_qpcFreq) {
            lastSummaryTick = elapsed;
            m_underrunCount = m_sharedHdr->Underruns;
            m_glitchCount = m_sharedHdr->UsbErrors + m_sharedHdr->PacketErrors;
            Log("stat: mode=kernel t=%.1fs submits=%lld completions=%lld usbErr=%ld pktErr=%ld "
                "underruns=%ld ring=%ld min=%ld max=%ld target=%llu F=%ld fbUpd=%lld "
                "notify=%ld cbCalls=%llu cbSlow=%llu maxCbUs=%llu\n",
                (double)elapsed / (double)m_qpcFreq,
                (long long)m_sharedHdr->OutSubmits,
                (long long)m_sharedHdr->OutCompletions,
                (long)m_sharedHdr->UsbErrors,
                (long)m_sharedHdr->PacketErrors,
                (long)m_sharedHdr->Underruns,
                (long)m_sharedHdr->RingFillBytes,
                (long)((m_sharedHdr->RingFillMinBytes == 0x7FFFFFFF) ? 0 : m_sharedHdr->RingFillMinBytes),
                (long)m_sharedHdr->RingFillMaxBytes,
                (unsigned long long)targetFill,
                (long)m_sharedHdr->FeedbackF,
                (long long)m_sharedHdr->FbUpdates,
                (long)m_sharedHdr->NotifySignals,
                cbCalls, cbSlowCallbacks,
                (unsigned long long)(m_qpcFreq > 0 ? (cbMaxTicks * 1000000LL) / m_qpcFreq : 0));
        }
    }

    // Stop kernel ASIO stream (automatically restores Windows WaveRT PCM if active!)
    DWORD stopRet = 0;
    DeviceIoControl(m_hKernelDev, IOCTL_MR3_ASIO_STOP, NULL, 0, NULL, 0, &stopRet, NULL);

    m_underrunCount = m_sharedHdr->Underruns;
    m_glitchCount = m_sharedHdr->UsbErrors + m_sharedHdr->PacketErrors;

    {
        char stamp[40];
        MR3GetLocalStamp(stamp, sizeof(stamp));
        Log("streamEnd: mode=kernel local=%s\n", stamp);
        Log("teardown: mode=kernel submits=%lld completions=%lld usbErr=%ld pktErr=%ld "
            "underruns=%ld fbUpd=%lld notify=%ld cbCalls=%llu cbSlow=%llu maxCbUs=%llu\n",
            (long long)m_sharedHdr->OutSubmits,
            (long long)m_sharedHdr->OutCompletions,
            (long)m_sharedHdr->UsbErrors,
            (long)m_sharedHdr->PacketErrors,
            (long)m_sharedHdr->Underruns,
            (long long)m_sharedHdr->FbUpdates,
            (long)m_sharedHdr->NotifySignals,
            cbCalls, cbSlowCallbacks,
            (unsigned long long)(m_qpcFreq > 0 ? (cbMaxTicks * 1000000LL) / m_qpcFreq : 0));
    }

    if (hAvrt) AvRevertMmThreadCharacteristics(hAvrt);
    timeEndPeriod(1);
}

// ===========================================================================
// Fallback Streaming Loop: Upgraded libusbK KISO Engine
// ===========================================================================

void CMoonRiver3Asio::StreamLoopLibusbK()
{
    timeBeginPeriod(1);
    DWORD mmTaskIndex = 0;
    HANDLE hAvrt = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmTaskIndex);
    if (hAvrt) {
        AvSetMmThreadPriority(hAvrt, AVRT_PRIORITY_CRITICAL);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    }

    const UCHAR EP_OUT = MR3_EP_OUT;
    const UCHAR EP_FB = MR3_EP_FB;
    const bool dsd = m_isDSD;
    const int pcmFormat = MR3GetPcmFormat();
    const int pcmAlt = (pcmFormat == 16) ? 1 : (pcmFormat == 24) ? 2 : 3;
    const size_t frameBytes = dsd ? 8 : (size_t)((pcmFormat / 8) * 2);
    const int np = MR3GetUrbPackets();
    const int ringCount = MR3GetRingCount(false);
    const int leadFrames = MR3GetLeadFrames();
    const int jitterMs = MR3GetJitterMs(false);
    const ULONG rate = (ULONG)(m_sampleRate + 0.5);
    const ULONG maxPkt = MR3_MAXPKT;
    const ULONG urbBufSize = (ULONG)np * maxPkt;

    const bool revBits = dsd && (D2RegGet("DsdRev", 0) != 0);
    const bool swapLR = dsd ? (D2RegGet("DsdSwap", 0) != 0) : (D2RegGet("PcmSwap", 0) != 0);

    uint32_t nominalF = dsd ? (uint32_t)(m_sampleRate * 0.256 + 0.5)
                            : (uint32_t)(m_sampleRate * 8.192 + 0.5);
    if (nominalF == 0) nominalF = 1;
    uint32_t F = nominalF;
    uint64_t acc = 0;

    LONGLONG cbMaxTicks = 0;
    unsigned long long cbCalls = 0, cbSlowCallbacks = 0;
    unsigned long long lateSubmits = 0, lateGapFrames = 0;
    ULONG maxLateGap = 0;

    const size_t blockOut = dsd ? ((size_t)m_bufferSize / 32) * 8
                                : (size_t)m_bufferSize * frameBytes;
    const double wireBytesPerSec = dsd ? (m_sampleRate / 4.0)
                                       : (m_sampleRate * (double)frameBytes);
    const double bytesPerMs = wireBytesPerSec / 1000.0;
    const size_t urbBytesNominal =
        (size_t)ceil(bytesPerMs * ((double)np / 8.0)) + (size_t)np;
    const size_t jitterBytes = (size_t)ceil(bytesPerMs * (double)jitterMs);
    const size_t baseTargetBytes = (urbBytesNominal > jitterBytes) ? urbBytesNominal : jitterBytes;
    size_t targetBytes = baseTargetBytes;
    const size_t boostStep = ((size_t)ceil(bytesPerMs) > 256) ? (size_t)ceil(bytesPerMs) : 256;
    const size_t maxBoostBytes = (size_t)ceil(bytesPerMs * 20.0);

    size_t ringCap = MR3RoundUp(baseTargetBytes + maxBoostBytes +
                                (size_t)(ringCount + 2) * urbBytesNominal +
                                blockOut * 4 + 4096, 64);
    if (ringCap < 65536) ringCap = 65536;
    ringCap = MR3RoundUp(ringCap, 24);

    BYTE *ringData = (BYTE *)malloc(ringCap);
    size_t ringHead = 0, ringTail = 0, ringLen = 0;

    struct Urb {
        PKISO_CONTEXT ctx;
        OVERLAPPED    ov;
        HANDLE        evt;
        BYTE         *buf;
        ULONG         len;
        ULONG         offs[MR3_K_MAX_URB_PKTS];
        bool          inFlight;
    };

    Urb *urbs = (Urb *)calloc((size_t)ringCount, sizeof(Urb));
    Urb *fbu = (Urb *)calloc(1, sizeof(Urb));
    bool ok = (ringData != NULL) && (urbs != NULL) && (fbu != NULL) && m_kUsb;

    for (int i = 0; ok && i < ringCount; i++) {
        ok = m_pIsoK_Init(&urbs[i].ctx, np, -1) == TRUE;
        urbs[i].buf = (BYTE *)malloc(urbBufSize);
        memset(&urbs[i].ov, 0, sizeof(OVERLAPPED));
        urbs[i].evt = CreateEventA(NULL, TRUE, FALSE, NULL);
        urbs[i].ov.hEvent = urbs[i].evt;
        urbs[i].inFlight = false;
        if (!urbs[i].ctx || !urbs[i].buf || !urbs[i].evt) ok = false;
    }
    if (ok) {
        ok = m_pIsoK_Init(&fbu->ctx, MR3_FB_PACKETS, -1) == TRUE;
        fbu->buf = (BYTE *)malloc(MR3_FB_PACKETS * 4);
        memset(&fbu->ov, 0, sizeof(OVERLAPPED));
        fbu->evt = CreateEventA(NULL, TRUE, FALSE, NULL);
        fbu->ov.hEvent = fbu->evt;
        fbu->inFlight = false;
        if (!fbu->ctx || !fbu->buf || !fbu->evt) ok = false;
    }

    if (!ok) {
        Log("stream(libusbK): allocation/init failed\n");
        SetError("Could not allocate the ASIO streaming engine.");
        if (urbs) {
            for (int i = 0; i < ringCount; i++) {
                if (urbs[i].ctx) m_pIsoK_Free(urbs[i].ctx);
                if (urbs[i].buf) free(urbs[i].buf);
                if (urbs[i].evt) CloseHandle(urbs[i].evt);
            }
        }
        if (fbu) {
            if (fbu->ctx) m_pIsoK_Free(fbu->ctx);
            if (fbu->buf) free(fbu->buf);
            if (fbu->evt) CloseHandle(fbu->evt);
        }
        free(urbs);
        free(fbu);
        free(ringData);
        if (hAvrt) AvRevertMmThreadCharacteristics(hAvrt);
        timeEndPeriod(1);
        return;
    }

    BYTE revTable[256];
    for (int i = 0; i < 256; i++) {
        BYTE b = (BYTE)i;
        b = (BYTE)(((b & 0xF0) >> 4) | ((b & 0x0F) << 4));
        b = (BYTE)(((b & 0xCC) >> 2) | ((b & 0x33) << 2));
        b = (BYTE)(((b & 0xAA) >> 1) | ((b & 0x55) << 1));
        revTable[i] = b;
    }

    auto ringSpace = [&]() -> size_t { return ringCap - ringLen; };

    auto pullBlock = [&]() -> bool {
        if (!m_callbacks || (!m_callbacks->bufferSwitch && !m_callbacks->bufferSwitchTimeInfo)) return false;
        if (!m_channelBuffers[0][m_bufferIndex] || !m_channelBuffers[1][m_bufferIndex]) return false;
        if (WaitForSingleObject(m_hStopEvent, 0) != WAIT_TIMEOUT) return false;
        if (blockOut == 0 || ringSpace() < blockOut) return false;

        const BYTE *L = (const BYTE *)m_channelBuffers[0][m_bufferIndex];
        const BYTE *R = (const BYTE *)m_channelBuffers[1][m_bufferIndex];
        LARGE_INTEGER cbStart, cbEnd;
        QueryPerformanceCounter(&cbStart);
        LONGLONG curPos = InterlockedCompareExchange64(&m_samplePos, 0, 0);
        InvokeHostCallback(m_bufferIndex, curPos, cbStart.QuadPart);
        m_bufferIndex ^= 1;
        InterlockedExchangeAdd64(&m_samplePos, (LONGLONG)m_bufferSize);

        MR3PackToRing(ringData, ringCap, ringTail, L, R,
                      dsd, pcmFormat, m_bufferSize, swapLR, revBits, revTable);
        ringLen += blockOut;

        QueryPerformanceCounter(&cbEnd);
        LONGLONG cbTicks = cbEnd.QuadPart - cbStart.QuadPart;
        cbCalls++;
        if (cbTicks > cbMaxTicks) cbMaxTicks = cbTicks;
        if (m_qpcFreq > 0 && cbTicks * 1000 > m_qpcFreq) {
            cbSlowCallbacks++;
            if (cbSlowCallbacks <= 20) {
                char stamp[40];
                MR3GetLocalStamp(stamp, sizeof(stamp));
                Log("cbSlow: local=%s us=%lld\n", stamp,
                    (long long)((cbTicks * 1000000LL) / m_qpcFreq));
            }
        }
        return true;
    };

    auto topUp = [&]() {
        int guard = 0;
        while (ringLen < targetBytes && guard++ < 1024) {
            if (!pullBlock()) break;
        }
    };

    auto fillUrb = [&](Urb *u) -> bool {
        u->len = 0;
        for (int p = 0; p < np; p++) {
            acc += F;
            ULONG n = (ULONG)(acc >> 16);
            acc -= ((uint64_t)n) << 16;
            ULONG nb = n * (ULONG)frameBytes;
            if (nb > maxPkt) nb = (maxPkt / (ULONG)frameBytes) * (ULONG)frameBytes;
            u->offs[p] = u->len;
            u->len += nb;
        }
        if (ringLen < u->len) {
            topUp();
            while (ringLen < u->len && pullBlock()) {}
        }
        ULONG need = u->len;
        ULONG off = 0;
        bool underrun = false;
        while (need > 0) {
            if (ringLen == 0) { underrun = true; break; }
            size_t avail = ringCap - ringHead;
            if (avail > ringLen) avail = ringLen;
            if (avail == 0) { ringHead = 0; continue; }
            size_t take = (need < avail) ? need : avail;
            memcpy(u->buf + off, ringData + ringHead, take);
            ringHead += take;
            if (ringHead == ringCap) ringHead = 0;
            ringLen -= take;
            off += (ULONG)take;
            need -= (ULONG)take;
        }
        if (underrun) {
            memset(u->buf + off, dsd ? 0x69 : 0x00, need);
            InterlockedIncrement(&m_underrunCount);
        }
        return !underrun;
    };

    // Use ASAP by default on libusbK fallback unless UseStartFrame=1 is forced
    const bool useAsap = (D2RegGet("UseStartFrame", 0) == 0);
    ULONG nextFrame = 0;
    ULONG fbNextFrame = 0;
    {
        UINT cur = 0;
        if (m_pUsbK_GetCurrentFrameNumber(m_kUsb, &cur)) nextFrame = (ULONG)cur;
        nextFrame += (ULONG)leadFrames;
        fbNextFrame = nextFrame;
    }

    auto submitOut = [&](Urb *u) -> bool {
        m_pIsoK_ReUse(u->ctx);
        MR3_KISO_CONTEXT *cx = (MR3_KISO_CONTEXT *)u->ctx;
        if (useAsap) {
            cx->Flags = 0; // USBD_START_ISO_TRANSFER_ASAP
            cx->StartFrame = 0;
        } else {
            UINT cur = 0;
            BOOL hasCur = m_pUsbK_GetCurrentFrameNumber(m_kUsb, &cur);
            ULONG s = nextFrame;
            if (hasCur && (LONG)(s - cur) <= 0) {
                ULONG expected = s;
                s = (ULONG)cur + 2;
                LONG gap = (LONG)(s - expected);
                lateSubmits++;
                if (gap > 0) {
                    lateGapFrames += (ULONG)gap;
                    if ((ULONG)gap > maxLateGap) maxLateGap = (ULONG)gap;
                }
            }
            cx->Flags = MR3_KISO_FLAG_SET_START_FRAME;
            cx->StartFrame = s;
            nextFrame = s + (ULONG)(np / 8);
        }
        for (int p = 0; p < np; p++) {
            MR3_KISO_PACKET pk;
            pk.Offset = u->offs[p];
            pk.Length = 0;
            pk.Status = 0;
            m_pIsoK_SetPacket(u->ctx, p, &pk);
        }
        ResetEvent(u->evt);
        SetLastError(0);
        BOOL r = m_pUsbK_IsoWritePipe(m_kUsb, EP_OUT, u->buf, u->len, &u->ov, u->ctx);
        if (!r && GetLastError() != ERROR_IO_PENDING) {
            u->inFlight = false;
            return false;
        }
        u->inFlight = true;
        return true;
    };

    auto submitFb = [&]() -> bool {
        m_pIsoK_ReUse(fbu->ctx);
        MR3_KISO_CONTEXT *cx = (MR3_KISO_CONTEXT *)fbu->ctx;
        // Keep explicit StartFrame for the Feedback IN pipe (8 packets = 8 ms, matching
        // the proven libusbK configuration). Switching this IN endpoint to ASAP or
        // shrinking it below 8 packets made libusbK complete immediately with zero
        // payload (fbUpdates dropped to 0), so leave it as StartFrame.
        UINT cur = 0;
        BOOL hasCur = m_pUsbK_GetCurrentFrameNumber(m_kUsb, &cur);
        ULONG s = fbNextFrame;
        if (hasCur && (LONG)(s - cur) <= 0) s = (ULONG)cur + 2;
        cx->Flags = MR3_KISO_FLAG_SET_START_FRAME;
        cx->StartFrame = s;
        fbNextFrame = s + MR3_FB_PACKETS;
        for (int p = 0; p < MR3_FB_PACKETS; p++) {
            MR3_KISO_PACKET pk;
            pk.Offset = p * 4;
            pk.Length = 0;
            pk.Status = 0;
            m_pIsoK_SetPacket(fbu->ctx, p, &pk);
        }
        ResetEvent(fbu->evt);
        SetLastError(0);
        BOOL r = m_pUsbK_IsoReadPipe(m_kUsb, EP_FB, fbu->buf, MR3_FB_PACKETS * 4,
                                     &fbu->ov, fbu->ctx);
        if (!r && GetLastError() != ERROR_IO_PENDING) {
            fbu->inFlight = false;
            return false;
        }
        fbu->inFlight = true;
        return true;
    };

    const size_t prefill = targetBytes + (size_t)(ringCount + 1) * urbBytesNominal;
    for (int guard = 0; ringLen < prefill && guard < 4096; guard++) {
        if (!pullBlock()) break;
    }

    int submitFails = 0;
    bool stopNow = false;
    for (int i = 0; i < ringCount; i++) {
        fillUrb(&urbs[i]);
        if (!submitOut(&urbs[i])) { submitFails++; break; }
    }
    submitFb();

    cbCalls = 0; cbSlowCallbacks = 0; cbMaxTicks = 0;
    lateSubmits = 0; lateGapFrames = 0; maxLateGap = 0;

    {
        char stamp[40];
        MR3GetLocalStamp(stamp, sizeof(stamp));
        Log("streamStart: mode=libusbK asap=%d local=%s dsd=%d rate=%lu pcm=%d alt=%d buf=%ld np=%d ring=%d\n",
            useAsap ? 1 : 0, stamp, dsd ? 1 : 0, rate, pcmFormat, dsd ? 4 : pcmAlt,
            (long)m_bufferSize, np, ringCount);
    }

    LARGE_INTEGER qpcStart;
    QueryPerformanceCounter(&qpcStart);
    LONGLONG lastSummaryTick = 0;
    size_t adaptiveBoost = 0;
    LONGLONG lastUnderrunTick = 0;
    int reapCursor = 0;
    int consecutiveGlitches = 0;
    int consecutiveRecoveries = 0;
    int fbConsecutiveFails = 0;
    LONGLONG fbRetryAfterTick = 0;

    unsigned long long completions = 0, submits = 0, fbReads = 0, fbValidUpdates = 0;

    while (!stopNow) {
        if (!fbu->inFlight) {
            LARGE_INTEGER nowFb;
            QueryPerformanceCounter(&nowFb);
            if (fbRetryAfterTick == 0 || nowFb.QuadPart >= fbRetryAfterTick) {
                submitFb();
            }
        }

        HANDLE waitHandles[MR3_K_MAX_RING + 2];
        DWORD nWait = 0;
        waitHandles[nWait++] = m_hStopEvent;
        for (int k = 0; k < ringCount; k++) {
            int idx = (reapCursor + k) % ringCount;
            if (urbs[idx].inFlight) waitHandles[nWait++] = urbs[idx].evt;
        }
        if (fbu->inFlight) waitHandles[nWait++] = fbu->evt;

        DWORD w = WaitForMultipleObjects(nWait, waitHandles, FALSE, 20);
        if (w == WAIT_OBJECT_0) break;

        // Reap feedback if signaled
        if (fbu->inFlight && WaitForSingleObject(fbu->evt, 0) == WAIT_OBJECT_0) {
            UINT x = 0;
            BOOL gr = m_pUsbK_GetOverlappedResult(m_kUsb, &fbu->ov, &x, FALSE);
            fbu->inFlight = false;
            fbReads++;
            MR3_KISO_CONTEXT *cx = (MR3_KISO_CONTEXT *)fbu->ctx;
            if (gr) {
                fbConsecutiveFails = 0;
                fbRetryAfterTick = 0;
                int count = cx->NumberOfPackets;
                if (count > MR3_FB_PACKETS) count = MR3_FB_PACKETS;
                uint32_t tol = (nominalF / 20U) + 64U;
                uint32_t lo = (nominalF > tol) ? (nominalF - tol) : 1U;
                uint32_t hi = nominalF + tol;
                for (int i = count - 1; i >= 0; i--) {
                    MR3_KISO_PACKET *fp =
                        (MR3_KISO_PACKET *)((BYTE *)fbu->ctx + offsetof(MR3_KISO_CONTEXT, IsoPackets));
                    if (fp[i].Length == 4 && fp[i].Status == 0) {
                        uint32_t v = 0;
                        memcpy(&v, fbu->buf + i * 4, 4);
                        if (v >= lo && v <= hi) {
                            F = v;
                            fbValidUpdates++;
                        }
                        break;
                    }
                }
                submitFb();
            } else {
                fbConsecutiveFails++;
                if (fbConsecutiveFails >= 4 && m_qpcFreq > 0) {
                    LARGE_INTEGER nowFb;
                    QueryPerformanceCounter(&nowFb);
                    fbRetryAfterTick = nowFb.QuadPart + (m_qpcFreq / 10LL); // 100 ms backoff
                } else {
                    submitFb();
                }
            }
        }

        // Batch-reap ALL completed OUT URBs in strict FIFO order
        for (int k = 0; k < ringCount; k++) {
            Urb *done = &urbs[reapCursor];
            if (!done->inFlight) {
                reapCursor = (reapCursor + 1) % ringCount;
                continue;
            }
            if (WaitForSingleObject(done->evt, 0) != WAIT_OBJECT_0) break;

            done->inFlight = false;
            completions++;
            UINT x = 0;
            BOOL gr = m_pUsbK_GetOverlappedResult(m_kUsb, &done->ov, &x, FALSE);
            DWORD gle = gr ? 0 : GetLastError();
            MR3_KISO_CONTEXT *cx = (MR3_KISO_CONTEXT *)done->ctx;
            if (!gr || cx->ErrorCount != 0 || cx->UrbHdrStatus != 0) {
                InterlockedIncrement(&m_glitchCount);
                consecutiveGlitches++;
                if (consecutiveGlitches == 1 || consecutiveGlitches == ringCount * 2) {
                    Log("usbGlitch: gr=%d gle=%lu errCnt=%u hdrStatus=0x%08lX consec=%d\n",
                        gr ? 1 : 0, (unsigned long)gle, (unsigned)cx->ErrorCount,
                        (unsigned long)cx->UrbHdrStatus, consecutiveGlitches);
                }
                if (consecutiveGlitches >= ringCount * 2) {
                    consecutiveRecoveries++;
                    if (consecutiveRecoveries > 50) {
                        Log("usbGlitch: aborting stream after %d consecutive recovery attempts\n",
                            consecutiveRecoveries);
                        stopNow = true;
                        break;
                    }
                    if (m_kUsb && m_pUsbK_AbortPipe) {
                        m_pUsbK_AbortPipe(m_kUsb, EP_OUT);
                    }
                    Sleep(5);
                    if (WaitForSingleObject(m_hStopEvent, 0) != WAIT_TIMEOUT) {
                        stopNow = true;
                        break;
                    }
                    consecutiveGlitches = 0;
                }
            } else {
                consecutiveGlitches = 0;
                consecutiveRecoveries = 0;
            }

            if (ringLen < urbBytesNominal) topUp();
            bool underrun = !fillUrb(done);
            if (underrun) {
                LARGE_INTEGER t;
                QueryPerformanceCounter(&t);
                lastUnderrunTick = t.QuadPart - qpcStart.QuadPart;
                if (adaptiveBoost < maxBoostBytes) {
                    adaptiveBoost += boostStep;
                    if (adaptiveBoost > maxBoostBytes) adaptiveBoost = maxBoostBytes;
                    targetBytes = baseTargetBytes + adaptiveBoost;
                    m_adaptiveExtraBytes = (LONG)adaptiveBoost;
                }
                topUp();
            }

            bool submitted = submitOut(done);
            for (int attempt = 0; !submitted && attempt < 20; attempt++) {
                Sleep(1);
                if (WaitForSingleObject(m_hStopEvent, 0) != WAIT_TIMEOUT) break;
                submitted = submitOut(done);
            }
            if (submitted) {
                submits++;
                submitFails = 0;
            } else {
                submitFails++;
                if (submitFails > 20) { stopNow = true; break; }
            }
            reapCursor = (reapCursor + 1) % ringCount;
        }

        topUp();

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        LONGLONG elapsed = now.QuadPart - qpcStart.QuadPart;
        if (m_qpcFreq > 0 && elapsed - lastSummaryTick >= m_qpcFreq) {
            lastSummaryTick = elapsed;
            if (adaptiveBoost > 0 && elapsed - lastUnderrunTick >= m_qpcFreq * 10LL) {
                adaptiveBoost = (adaptiveBoost > boostStep) ? (adaptiveBoost - boostStep) : 0;
                targetBytes = baseTargetBytes + adaptiveBoost;
                m_adaptiveExtraBytes = (LONG)adaptiveBoost;
                lastUnderrunTick = elapsed;
            }
            Log("stat: mode=libusbK t=%.1fs submits=%llu completions=%llu glitches=%ld underruns=%ld "
                "ring=%llu target=%llu boost=%llu F=%u fbReads=%llu fbUpdates=%llu "
                "resyncs=%llu gapFrames=%llu maxGap=%lu cbCalls=%llu cbSlow=%llu maxCbUs=%llu\n",
                (double)elapsed / (double)m_qpcFreq, submits, completions,
                (long)m_glitchCount, (long)m_underrunCount,
                (unsigned long long)ringLen, (unsigned long long)targetBytes,
                (unsigned long long)adaptiveBoost, F, fbReads, fbValidUpdates,
                lateSubmits, lateGapFrames, maxLateGap, cbCalls, cbSlowCallbacks,
                (unsigned long long)(m_qpcFreq > 0 ? (cbMaxTicks * 1000000LL) / m_qpcFreq : 0));
        }
    }

    if (m_kUsb) {
        m_pUsbK_AbortPipe(m_kUsb, EP_OUT);
        m_pUsbK_AbortPipe(m_kUsb, EP_FB);
    }
    for (int i = 0; i < ringCount; i++) {
        if (urbs[i].inFlight) {
            WaitForSingleObject(urbs[i].evt, 1000);
            UINT x = 0;
            m_pUsbK_GetOverlappedResult(m_kUsb, &urbs[i].ov, &x, FALSE);
            urbs[i].inFlight = false;
        }
        if (urbs[i].ctx) m_pIsoK_Free(urbs[i].ctx);
        if (urbs[i].buf) free(urbs[i].buf);
        if (urbs[i].evt) CloseHandle(urbs[i].evt);
    }
    if (fbu->inFlight) {
        WaitForSingleObject(fbu->evt, 1000);
        UINT x = 0;
        m_pUsbK_GetOverlappedResult(m_kUsb, &fbu->ov, &x, FALSE);
        fbu->inFlight = false;
    }
    if (fbu->ctx) m_pIsoK_Free(fbu->ctx);
    if (fbu->buf) free(fbu->buf);
    if (fbu->evt) CloseHandle(fbu->evt);
    free(urbs);
    free(fbu);
    free(ringData);

    if (m_kUsb) m_pUsbK_SetAltInterface(m_kUsb, MR3_IF_PLAYBACK, FALSE, 0);

    Log("teardown: mode=libusbK submits=%llu completions=%llu glitches=%ld underruns=%ld "
        "fbUpdates=%llu resyncs=%llu gapFrames=%llu cbCalls=%llu cbSlow=%llu maxCbUs=%llu\n",
        submits, completions, (long)m_glitchCount, (long)m_underrunCount,
        fbValidUpdates, lateSubmits, lateGapFrames, cbCalls, cbSlowCallbacks,
        (unsigned long long)(m_qpcFreq > 0 ? (cbMaxTicks * 1000000LL) / m_qpcFreq : 0));

    if (hAvrt) AvRevertMmThreadCharacteristics(hAvrt);
    timeEndPeriod(1);
}

// ---------------------------------------------------------------------------
// IASIO implementation
// ---------------------------------------------------------------------------

STDMETHODIMP_(ASIOBool) CMoonRiver3Asio::init(void *sysHandle)
{
    m_hwnd = (HWND)sysHandle;
    OpenLog();
    if (!OpenDevice()) {
        return ASIOFalse;
    }
    strcpy(m_lastError, "No error.");
    return ASIOTrue;
}

STDMETHODIMP_(void) CMoonRiver3Asio::getDriverName(char *name)
{
    if (name) strcpy(name, MR3_DRIVER_NAME);
}

STDMETHODIMP_(long) CMoonRiver3Asio::getDriverVersion()
{
    return 0x00020003L;
}

STDMETHODIMP_(void) CMoonRiver3Asio::getErrorMessage(char *string)
{
    if (!string) return;
    const char *msg = (m_lastError[0]) ? m_lastError : "No error.";
    strncpy(string, msg, 255);
    string[255] = 0;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getChannels(long *numInputChannels, long *numOutputChannels)
{
    if (numInputChannels) *numInputChannels = 0;
    if (numOutputChannels) *numOutputChannels = 2;
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getLatencies(long *inputLatency, long *outputLatency)
{
    if (inputLatency) *inputLatency = 0;
    if (outputLatency) {
        long extra = (m_bufferSize > 0)
            ? MR3EstimateQueueSamples(m_useKernel, m_isDSD, m_sampleRate, m_bufferSize)
            : 0;
        if (!m_useKernel && m_bufferSize > 0 && m_adaptiveExtraBytes > 0) {
            if (m_isDSD) {
                extra += (long)m_adaptiveExtraBytes * 4;
            } else {
                int pcmFormat = MR3GetPcmFormat();
                long frameBytes = (long)((pcmFormat / 8) * 2);
                extra += m_adaptiveExtraBytes / frameBytes;
            }
        }
        m_softwareLatencySamples = extra;
        *outputLatency = m_bufferSize + extra;
    }
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getBufferSize(long *minSize, long *maxSize,
                                                        long *preferredSize, long *granularity)
{
    if (minSize) *minSize = m_useKernel ? 32 : 64;
    if (maxSize) *maxSize = 65536;
    if (preferredSize) {
        *preferredSize = MR3PreferredBuffer(m_sampleRate, m_isDSD, m_useKernel);
    }
    if (granularity) *granularity = m_useKernel ? 32 : 64;
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::canSampleRate(ASIOSampleRate sampleRate)
{
    if (sampleRate == 44100.0 || sampleRate == 48000.0 ||
        sampleRate == 88200.0 || sampleRate == 96000.0 ||
        sampleRate == 176400.0 || sampleRate == 192000.0 ||
        sampleRate == 352800.0 || sampleRate == 384000.0) {
        return ASE_OK;
    }
    if (sampleRate == 2822400.0 || sampleRate == 5644800.0 || sampleRate == 11289600.0) {
        return ASE_OK;
    }
    return ASE_NoClock;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getSampleRate(ASIOSampleRate *sampleRate)
{
    if (sampleRate) *sampleRate = m_sampleRate;
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::setSampleRate(ASIOSampleRate sampleRate)
{
    if (m_active) return ASE_InvalidMode;
    if (canSampleRate(sampleRate) != ASE_OK) return ASE_NoClock;
    m_sampleRate = sampleRate;
    m_isDSD = MR3IsDsdRate(sampleRate);
    if (m_callbacks && m_callbacks->sampleRateDidChange) {
        m_callbacks->sampleRateDidChange(m_sampleRate);
    }
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getClockSources(ASIOClockSource *clocks, long *numSources)
{
    if (!numSources) return ASE_InvalidParameter;
    *numSources = 1;
    if (!clocks) return ASE_OK;
    clocks[0].index = 0;
    clocks[0].associatedChannel = -1;
    clocks[0].associatedGroup = -1;
    clocks[0].isCurrentSource = ASIOTrue;
    strcpy(clocks[0].name, "MoonRiver 3 Internal Clock");
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::setClockSource(long reference)
{
    return (reference == 0) ? ASE_OK : ASE_NotPresent;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getSamplePosition(ASIOSamples *sPos, ASIOTimeStamp *tStamp)
{
    LONGLONG pos = 0;
    LONGLONG qpc = 0;
    if (m_useKernel && m_sharedHdr && m_sharedHdr->Active) {
        pos = InterlockedCompareExchange64(&m_sharedHdr->SamplePosition, 0, 0);
        qpc = InterlockedCompareExchange64(&m_sharedHdr->LastDpcQpc, 0, 0);
    } else {
        pos = InterlockedCompareExchange64(&m_samplePos, 0, 0);
    }
    if (qpc <= 0) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        qpc = now.QuadPart;
    }

    if (sPos) {
        uint64_t up = (pos > 0) ? (uint64_t)pos : 0ULL;
        sPos->lo = (unsigned long)(up & 0xFFFFFFFFULL);
        sPos->hi = (unsigned long)(up >> 32);
    }
    if (tStamp) {
        uint64_t ns = QpcToNanoseconds(qpc);
        tStamp->lo = (unsigned long)(ns & 0xFFFFFFFFULL);
        tStamp->hi = (unsigned long)(ns >> 32);
    }
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::getChannelInfo(ASIOChannelInfo *info)
{
    if (!info) return ASE_InvalidParameter;
    if (info->isInput) return ASE_InvalidParameter;
    if (info->channel < 0 || info->channel >= 2) return ASE_InvalidParameter;

    info->isActive = ASIOTrue;
    info->channelGroup = 0;
    if (m_isDSD) {
        info->type = ASIOSTDSDInt8MSB1;
    } else {
        int fmt = MR3GetPcmFormat();
        if (fmt == 16) info->type = ASIOSTInt16LSB;
        else if (fmt == 24) info->type = ASIOSTInt24LSB;
        else info->type = ASIOSTInt32LSB;
    }
    snprintf(info->name, sizeof(info->name), "MoonRiver 3 %s",
             (info->channel == 0) ? "L" : "R");
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::createBuffers(ASIOBufferInfo *bufferInfos,
                                                         long numChannels, long bufferSize,
                                                         ASIOCallbacks *callbacks)
{
    if (!bufferInfos || !callbacks || numChannels < 1) return ASE_InvalidParameter;
    long minSz = m_useKernel ? 32 : 64;
    if (bufferSize < minSz) bufferSize = minSz;
    if (bufferSize > 65536) bufferSize = 65536;

    disposeBuffers();
    m_bufferSize = bufferSize;
    m_callbacks = callbacks;
    m_bufferInfos = bufferInfos;
    m_bufferIndex = 0;
    InterlockedExchange64(&m_samplePos, 0);

    m_hostSupportsTimeInfo = false;
    if (callbacks->bufferSwitchTimeInfo && callbacks->asioMessage) {
        if (callbacks->asioMessage(MR3_kAsioSelectorSupported, MR3_kAsioSupportsTimeInfo, NULL, NULL) == 1 &&
            callbacks->asioMessage(MR3_kAsioSupportsTimeInfo, 0, NULL, NULL) == 1) {
            m_hostSupportsTimeInfo = true;
        }
    }

    size_t bytesPerBuffer = (size_t)m_bufferSize * 4 + 64;
    for (int ch = 0; ch < 2; ch++) {
        for (int b = 0; b < 2; b++) {
            m_channelBuffers[ch][b] = calloc(1, bytesPerBuffer);
            if (!m_channelBuffers[ch][b]) {
                disposeBuffers();
                return ASE_NoMemory;
            }
        }
    }

    long outlined = 0;
    for (long i = 0; i < numChannels; i++) {
        if (bufferInfos[i].isInput) continue;
        if (bufferInfos[i].channelNum < 0 || bufferInfos[i].channelNum >= 2) {
            disposeBuffers();
            return ASE_InvalidParameter;
        }
        long ch = bufferInfos[i].channelNum;
        bufferInfos[i].buffers[0] = m_channelBuffers[ch][0];
        bufferInfos[i].buffers[1] = m_channelBuffers[ch][1];
        outlined++;
    }
    if (outlined == 0) {
        disposeBuffers();
        return ASE_InvalidParameter;
    }
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::disposeBuffers()
{
    stop();
    for (int ch = 0; ch < 2; ch++) {
        for (int b = 0; b < 2; b++) {
            if (m_channelBuffers[ch][b]) {
                free(m_channelBuffers[ch][b]);
                m_channelBuffers[ch][b] = NULL;
            }
        }
    }
    m_bufferInfos = NULL;
    m_callbacks = NULL;
    m_hostSupportsTimeInfo = false;
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::controlPanel()
{
    char msg[512];
    snprintf(msg, sizeof(msg),
        "MOONDROP MOONRIVER 3 ASIO\n"
        "Backend: %s\n"
        "Native DSD64/128/256 (Alt 4 RAW_DATA) and PCM 16/24/32-bit.\n"
        "Hardware: VID 35D8 / PID 43DA, AudioStreaming Interface 3.\n"
        "Current format: %s, preferred buffer %d samples.\n"
        "Status: %s",
        m_useKernel ? "Unified Kernel Driver (mr3audio.sys: DPC ASIO + Windows PCM)"
                    : "libusbK Fallback (user-mode KISO)",
        m_isDSD ? "DSD" : "PCM",
        MR3PreferredBuffer(m_sampleRate, m_isDSD, m_useKernel),
        m_deviceOpen ? "device open" : "device not present");
    MessageBoxA(m_hwnd, msg, "MoonRiver 3 Control Panel", MB_OK | MB_ICONINFORMATION);
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::future(long selector, void *opt)
{
    switch (selector) {
        case kAsioCanDoIoFormat: {
            ASIOIoFormat *fmt = (ASIOIoFormat *)opt;
            if (fmt && (fmt->FormatType == kASIODSDFormat || fmt->FormatType == kASIOPCMFormat)) {
                return (ASIOError)ASE_SUCCESS;
            }
            return ASE_NotPresent;
        }
        case kAsioSetIoFormat: {
            if (m_active) return ASE_InvalidMode;
            ASIOIoFormat *fmt = (ASIOIoFormat *)opt;
            if (fmt) {
                if (fmt->FormatType == kASIODSDFormat) {
                    m_isDSD = true;
                    return (ASIOError)ASE_SUCCESS;
                } else if (fmt->FormatType == kASIOPCMFormat) {
                    m_isDSD = false;
                    return (ASIOError)ASE_SUCCESS;
                }
            }
            return ASE_NotPresent;
        }
        case kAsioGetIoFormat: {
            ASIOIoFormat *fmt = (ASIOIoFormat *)opt;
            if (fmt) {
                fmt->FormatType = m_isDSD ? kASIODSDFormat : kASIOPCMFormat;
                return (ASIOError)ASE_SUCCESS;
            }
            return ASE_NotPresent;
        }
    }
    return ASE_NotPresent;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::outputReady()
{
    return ASE_OK;
}

// ---------------------------------------------------------------------------
// Start / stop
// ---------------------------------------------------------------------------

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::start()
{
    if (m_active) return ASE_OK;
    if (!m_callbacks || (!m_callbacks->bufferSwitch && !m_callbacks->bufferSwitchTimeInfo) ||
        m_bufferSize <= 0 || !m_channelBuffers[0][0] || !m_channelBuffers[1][0]) {
        SetError("createBuffers must be called before start.");
        return ASE_InvalidMode;
    }
    if (!OpenDevice()) return ASE_NotPresent;

    OpenLog();
    m_isDSD = MR3IsDsdRate(m_sampleRate);
    m_glitchCount = 0;
    m_underrunCount = 0;
    m_adaptiveExtraBytes = 0;
    m_bufferIndex = 0;
    InterlockedExchange64(&m_samplePos, 0);

    if (!m_useKernel) {
        int pcmFormat = MR3GetPcmFormat();
        int pcmAlt = (pcmFormat == 16) ? 1 : (pcmFormat == 24) ? 2 : 3;
        UCHAR alt = m_isDSD ? 4 : (UCHAR)pcmAlt;
        ULONG clockFreq = m_isDSD ? (ULONG)(m_sampleRate / 32.0 + 0.5)
                                  : (ULONG)(m_sampleRate + 0.5);
        bool altOk = SetPlaybackAlt(alt);
        bool clkOk = altOk ? SetSampleFrequency(clockFreq) : false;
        Log("alt=%d altOk=%d clockFreq=%lu clkOk=%d\n", alt, altOk ? 1 : 0, clockFreq, clkOk ? 1 : 0);
        if (!altOk) {
            SetError("Could not select Interface 3 alternate setting %d.", alt);
            return ASE_HWMalfunction;
        }
        if (!clkOk) {
            SetPlaybackAlt(0);
            SetError("Could not set UAC2 clock source 1 to %lu Hz.", clockFreq);
            return ASE_HWMalfunction;
        }
    }

    m_softwareLatencySamples =
        MR3EstimateQueueSamples(m_useKernel, m_isDSD, m_sampleRate, m_bufferSize);

    m_hStopEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!m_hStopEvent) {
        if (!m_useKernel) SetPlaybackAlt(0);
        SetError("CreateEvent failed.");
        return ASE_InvalidMode;
    }

    m_active = true;
    m_hThread = CreateThread(NULL, 0, StreamingThreadProc, this, 0, NULL);
    if (!m_hThread) {
        m_active = false;
        CloseHandle(m_hStopEvent);
        m_hStopEvent = NULL;
        if (!m_useKernel) SetPlaybackAlt(0);
        SetError("CreateThread failed.");
        return ASE_InvalidMode;
    }
    strcpy(m_lastError, "No error.");
    return ASE_OK;
}

STDMETHODIMP_(ASIOError) CMoonRiver3Asio::stop()
{
    if (!m_active && !m_hThread) {
        return ASE_OK;
    }
    m_active = false;

    if (m_hStopEvent) SetEvent(m_hStopEvent);

    if (!m_useKernel && m_kUsb && m_pUsbK_AbortPipe) {
        m_pUsbK_AbortPipe(m_kUsb, MR3_EP_OUT);
        m_pUsbK_AbortPipe(m_kUsb, MR3_EP_FB);
    }

    if (GetCurrentThreadId() == m_streamThreadId) {
        return ASE_OK;
    }

    if (m_hThread) {
        DWORD w = WaitForSingleObject(m_hThread, 5000);
        if (w != WAIT_OBJECT_0) {
            Log("stop: stream thread did not exit in 5 s (wait=%lu)\n", w);
            return ASE_HWMalfunction;
        }
        CloseHandle(m_hThread);
        m_hThread = NULL;
    }
    if (m_hStopEvent) {
        CloseHandle(m_hStopEvent);
        m_hStopEvent = NULL;
    }
    if (!m_useKernel && m_kUsb) {
        m_pUsbK_SetAltInterface(m_kUsb, MR3_IF_PLAYBACK, FALSE, 0);
    }
    return ASE_OK;
}

DWORD WINAPI CMoonRiver3Asio::StreamingThreadProc(LPVOID lpParam)
{
    CMoonRiver3Asio *pThis = (CMoonRiver3Asio *)lpParam;
    pThis->m_streamThreadId = GetCurrentThreadId();
    if (pThis->m_useKernel) {
        pThis->StreamLoopKernel();
    } else {
        pThis->StreamLoopLibusbK();
    }
    pThis->m_streamThreadId = 0;
    return 0;
}
