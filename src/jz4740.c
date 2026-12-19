#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <mmsystem.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include "jz4740.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef AUDCLNT_E_DEVICE_INVALIDATED
#define AUDCLNT_E_DEVICE_INVALIDATED ((HRESULT)0x88890004L)
#endif

static const GUID MIC_KSDATAFORMAT_SUBTYPE_PCM = {
    0x00000001u, 0x0000u, 0x0010u, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID MIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = {
    0x00000003u, 0x0000u, 0x0010u, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}
};
static const GUID MIC_IID_IAppCapabilityStatics = {
    0x7c353e2au, 0x46eeu, 0x44e5u, {0xaf, 0x3d, 0x6a, 0xd3, 0xfc, 0x49, 0xbd, 0x22}
};
static const GUID MIC_IID_IAppCapability2 = {
    0x11c7ccb6u, 0xc74fu, 0x50a3u, {0xb9, 0x60, 0x88, 0x00, 0x87, 0x67, 0xd9, 0x39}
};
static const GUID MIC_IID_IAsyncInfo = {
    0x00000036u, 0x0000u, 0x0000u, {0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}
};

/* Thread-safe AppCapability consent state (written by worker thread, read on main thread) */
static volatile LONG g_mic_consent_state = 0; /* 0=NONE, 1=RUNNING, 2=DONE */
static volatile LONG g_mic_cap_before = -1;
static volatile LONG g_mic_cap_after = -1;
static volatile LONG g_mic_cap_hr = 0;
static volatile LONG g_mic_req_async_status = -1;
static volatile LONG g_mic_req_hr = 0;
static bool g_mic_consent_logged = false;

#define AUDIO_SLOTS 16
#define MIC_SLOTS 8
#define MIC_RING_BYTES (128u * 1024u)

typedef struct {
    HWAVEOUT hwo;
    uint32_t rate;
    uint16_t channels;
    WAVEHDR  hdrs[AUDIO_SLOTS];
    uint8_t *bufs[AUDIO_SLOTS];
    size_t   caps[AUDIO_SLOTS];
    int      next_slot;
    uint32_t last_logged_rate;
    uint16_t last_logged_ch;
} JzAudio;

typedef struct {
    HWAVEIN  hwi;
    bool     use_wasapi;
    IMMDeviceEnumerator *wasapi_enum;
    IMMDevice           *wasapi_dev;
    IAudioClient        *wasapi_client;
    IAudioCaptureClient *wasapi_capture;
    uint16_t wasapi_bits;
    bool     wasapi_is_float;
    bool     live_audio_logged;
    int32_t  peak_seen;
    uint64_t captured_frames;
    uint32_t rate;
    uint32_t hw_rate;
    uint16_t hw_channels;
    WAVEHDR  hdrs[MIC_SLOTS];
    uint8_t *bufs[MIC_SLOTS];
    size_t   caps[MIC_SLOTS];
    size_t   buf_bytes;
    uint8_t *ring;
    uint32_t ring_r;
    uint32_t ring_w;
    uint32_t ring_count;
    uint64_t rs_phase;
    int16_t  rs_prev_l;
    int16_t  rs_prev_r;
    uint32_t poll_cycles;
    uint32_t idle_cycles;
    uint32_t retry_cycles;
    uint32_t last_logged_rate;
    uint32_t last_logged_iss;
    bool     open_failed;
    bool     fail_logged;
    MMRESULT last_fail_err;
    UINT     last_fail_devs;
} JzMic;

static const uint32_t icdc_rate_tbl[16] = {
    96000, 48000, 44100, 32000, 24000, 22050, 16000, 12000,
    11025,  9600,  8000, 22050, 22050, 22050, 22050, 22050
};

static uint32_t g_rgb565_lut[65536];
static bool     g_rgb565_lut_init = false;

static void init_rgb565_lut(void) {
    if (g_rgb565_lut_init) return;
    for (uint32_t px = 0; px < 65536u; px++) {
        uint32_t r = ((px >> 11) & 0x1Fu) << 3;
        uint32_t g = ((px >> 5)  & 0x3Fu) << 2;
        uint32_t b = (px & 0x1Fu) << 3;
        g_rgb565_lut[px] = (r << 16) | (g << 8) | b;
    }
    g_rgb565_lut_init = true;
}

static void audio_close_hw(JzAudio *a) {
    if (!a || !a->hwo) return;
    waveOutReset(a->hwo);
    for (int i = 0; i < AUDIO_SLOTS; i++) {
        if (a->hdrs[i].dwFlags & WHDR_PREPARED) {
            waveOutUnprepareHeader(a->hwo, &a->hdrs[i], sizeof(WAVEHDR));
        }
        a->hdrs[i].dwFlags = 0;
    }
    waveOutClose(a->hwo);
    a->hwo = NULL;
}

static void audio_destroy(Jz4740Soc *soc) {
    JzAudio *a = (JzAudio *)soc->audio;
    if (!a) return;
    audio_close_hw(a);
    for (int i = 0; i < AUDIO_SLOTS; i++) {
        free(a->bufs[i]);
        a->bufs[i] = NULL;
        a->caps[i] = 0;
    }
    free(a);
    soc->audio = NULL;
}

static int audio_pending_count(Jz4740Soc *soc) {
    JzAudio *a = (JzAudio *)soc->audio;
    if (!a || !a->hwo) return 0;
    int pending = 0;
    for (int i = 0; i < AUDIO_SLOTS; i++) {
        if ((a->hdrs[i].dwFlags & WHDR_PREPARED) && !(a->hdrs[i].dwFlags & WHDR_DONE)) {
            pending++;
        }
    }
    return pending;
}

static void audio_submit(Jz4740Soc *soc, const uint8_t *pcm, uint32_t nbytes,
                         uint32_t rate, uint16_t channels) {
    if (!soc->audio_enabled || !pcm || nbytes == 0) return;
    if (!soc->audio) {
        soc->audio = calloc(1, sizeof(JzAudio));
        if (!soc->audio) return;
    }
    JzAudio *a = (JzAudio *)soc->audio;
    if (!a->hwo || a->rate != rate || a->channels != channels) {
        audio_close_hw(a);
        WAVEFORMATEX wfx;
        memset(&wfx, 0, sizeof(wfx));
        wfx.wFormatTag      = WAVE_FORMAT_PCM;
        wfx.nChannels       = channels;
        wfx.nSamplesPerSec  = rate;
        wfx.wBitsPerSample  = 16;
        wfx.nBlockAlign     = (WORD)(channels * 2);
        wfx.nAvgBytesPerSec = rate * wfx.nBlockAlign;
        if (waveOutOpen(&a->hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            a->hwo = NULL;
            return;
        }
        a->rate = rate;
        a->channels = channels;
        a->next_slot = 0;
    }

    int slot = -1;
    for (int k = 0; k < AUDIO_SLOTS; k++) {
        int idx = (a->next_slot + k) % AUDIO_SLOTS;
        if (!(a->hdrs[idx].dwFlags & WHDR_PREPARED) || (a->hdrs[idx].dwFlags & WHDR_DONE)) {
            slot = idx;
            break;
        }
    }
    if (slot < 0) return; /* Queue full, drop without blocking GUI */

    if (a->hdrs[slot].dwFlags & WHDR_PREPARED) {
        waveOutUnprepareHeader(a->hwo, &a->hdrs[slot], sizeof(WAVEHDR));
    }
    if (a->caps[slot] < nbytes) {
        uint8_t *nb = (uint8_t *)realloc(a->bufs[slot], nbytes);
        if (!nb) return;
        a->bufs[slot] = nb;
        a->caps[slot] = nbytes;
    }
    memcpy(a->bufs[slot], pcm, nbytes);
    memset(&a->hdrs[slot], 0, sizeof(WAVEHDR));
    a->hdrs[slot].lpData = (LPSTR)a->bufs[slot];
    a->hdrs[slot].dwBufferLength = nbytes;
    if (waveOutPrepareHeader(a->hwo, &a->hdrs[slot], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
        waveOutWrite(a->hwo, &a->hdrs[slot], sizeof(WAVEHDR));
        a->next_slot = (slot + 1) % AUDIO_SLOTS;
    }
}

static inline bool mic_is_open(const JzMic *m) {
    return m && ((m->use_wasapi && m->wasapi_capture != NULL) || m->hwi != NULL);
}

static void mic_close_hw(JzMic *m) {
    if (!m) return;
    if (m->use_wasapi || m->wasapi_client || m->wasapi_capture || m->wasapi_dev || m->wasapi_enum) {
        if (m->wasapi_client) {
            IAudioClient_Stop(m->wasapi_client);
        }
        if (m->wasapi_capture) {
            IAudioCaptureClient_Release(m->wasapi_capture);
            m->wasapi_capture = NULL;
        }
        if (m->wasapi_client) {
            IAudioClient_Release(m->wasapi_client);
            m->wasapi_client = NULL;
        }
        if (m->wasapi_dev) {
            IMMDevice_Release(m->wasapi_dev);
            m->wasapi_dev = NULL;
        }
        if (m->wasapi_enum) {
            IMMDeviceEnumerator_Release(m->wasapi_enum);
            m->wasapi_enum = NULL;
        }
        m->use_wasapi = false;
        m->wasapi_bits = 0;
        m->wasapi_is_float = false;
    }
    if (m->hwi) {
        waveInStop(m->hwi);
        waveInReset(m->hwi);
        for (int i = 0; i < MIC_SLOTS; i++) {
            if (m->hdrs[i].dwFlags & WHDR_PREPARED) {
                waveInUnprepareHeader(m->hwi, &m->hdrs[i], sizeof(WAVEHDR));
            }
            m->hdrs[i].dwFlags = 0;
        }
        waveInClose(m->hwi);
        m->hwi = NULL;
    }
    m->rate = 0;
    m->hw_rate = 0;
    m->hw_channels = 0;
    m->ring_r = 0;
    m->ring_w = 0;
    m->ring_count = 0;
    m->rs_phase = 0;
    m->rs_prev_l = 0;
    m->rs_prev_r = 0;
    m->idle_cycles = 0;
}

static void mic_destroy(Jz4740Soc *soc) {
    JzMic *m = (JzMic *)soc->mic;
    if (!m) return;
    mic_close_hw(m);
    for (int i = 0; i < MIC_SLOTS; i++) {
        free(m->bufs[i]);
        m->bufs[i] = NULL;
        m->caps[i] = 0;
    }
    free(m->ring);
    m->ring = NULL;
    free(m);
    soc->mic = NULL;
}

static void mic_ring_push_bytes(JzMic *m, const uint8_t *src, uint32_t len) {
    if (len == 0) return;
    uint32_t first = MIC_RING_BYTES - m->ring_w;
    if (first > len) first = len;
    memcpy(m->ring + m->ring_w, src, first);
    if (len > first) {
        memcpy(m->ring, src + first, len - first);
    }
    m->ring_w = (m->ring_w + len) % MIC_RING_BYTES;
    m->ring_count += len;
}

static DWORD WINAPI mic_consent_thread_proc(LPVOID param) {
    (void)param;
    typedef HRESULT (WINAPI *PFN_RoInitialize)(int);
    typedef void    (WINAPI *PFN_RoUninitialize)(void);
    typedef HRESULT (WINAPI *PFN_WindowsCreateString)(LPCWSTR, UINT32, void **);
    typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(void *);
    typedef HRESULT (WINAPI *PFN_RoGetActivationFactory)(void *, REFIID, void **);

    HMODULE combase = LoadLibraryA("combase.dll");
    if (!combase) {
        InterlockedExchange(&g_mic_cap_hr, (LONG)E_FAIL);
        InterlockedExchange(&g_mic_consent_state, 2);
        return 0;
    }

    PFN_RoInitialize pRoInit = (PFN_RoInitialize)GetProcAddress(combase, "RoInitialize");
    PFN_RoUninitialize pRoUninit = (PFN_RoUninitialize)GetProcAddress(combase, "RoUninitialize");
    PFN_WindowsCreateString pWcs = (PFN_WindowsCreateString)GetProcAddress(combase, "WindowsCreateString");
    PFN_WindowsDeleteString pWds = (PFN_WindowsDeleteString)GetProcAddress(combase, "WindowsDeleteString");
    PFN_RoGetActivationFactory pRoGet = (PFN_RoGetActivationFactory)GetProcAddress(combase, "RoGetActivationFactory");
    if (!pRoInit || !pRoUninit || !pWcs || !pWds || !pRoGet) {
        FreeLibrary(combase);
        InterlockedExchange(&g_mic_cap_hr, (LONG)E_NOINTERFACE);
        InterlockedExchange(&g_mic_consent_state, 2);
        return 0;
    }

    HRESULT ro_hr = pRoInit(1); /* RO_INIT_MULTITHREADED */
    if (FAILED(ro_hr) && ro_hr != RPC_E_CHANGED_MODE) {
        FreeLibrary(combase);
        InterlockedExchange(&g_mic_cap_hr, (LONG)ro_hr);
        InterlockedExchange(&g_mic_consent_state, 2);
        return 0;
    }

    const wchar_t *cls = L"Windows.Security.Authorization.AppCapabilityAccess.AppCapability";
    const wchar_t *cap = L"microphone";
    const wchar_t *msg = L"BBK T900 Emulator microphone passthrough";
    void *hClass = NULL;
    void *hCap = NULL;
    void *hMsg = NULL;
    pWcs(cls, (UINT32)wcslen(cls), &hClass);
    pWcs(cap, (UINT32)wcslen(cap), &hCap);
    pWcs(msg, (UINT32)wcslen(msg), &hMsg);

    typedef HRESULT (STDMETHODCALLTYPE *PFN_QI)(void *, REFIID, void **);
    typedef ULONG   (STDMETHODCALLTYPE *PFN_Release)(void *);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_Create)(void *, void *, void **);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_PutMsg)(void *, void *);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_ReqAsync)(void *, void **);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_CheckAccess)(void *, int *);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_GetStatus)(void *, int *);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_GetErrCode)(void *, HRESULT *);
    typedef HRESULT (STDMETHODCALLTYPE *PFN_GetResults)(void *, int *);

    void **factory = NULL;
    HRESULT hr = pRoGet(hClass, &MIC_IID_IAppCapabilityStatics, (void **)&factory);
    HRESULT final_hr = hr;
    if (SUCCEEDED(hr) && factory) {
        void **appCap = NULL;
        hr = ((PFN_Create)((void **)*factory)[8])(factory, hCap, (void **)&appCap);
        final_hr = hr;
        if (SUCCEEDED(hr) && appCap) {
            int before_status = -1;
            hr = ((PFN_CheckAccess)((void **)*appCap)[9])(appCap, &before_status);
            final_hr = hr;
            InterlockedExchange(&g_mic_cap_before, (LONG)before_status);
            InterlockedExchange(&g_mic_cap_after, (LONG)before_status);

            if (SUCCEEDED(hr) && before_status == 3) { /* UserPromptRequired */
                void **appCap2 = NULL;
                if (SUCCEEDED(((PFN_QI)((void **)*appCap)[0])(appCap, &MIC_IID_IAppCapability2, (void **)&appCap2)) && appCap2) {
                    if (hMsg) {
                        ((PFN_PutMsg)((void **)*appCap2)[7])(appCap2, hMsg);
                    }
                    ((PFN_Release)((void **)*appCap2)[2])(appCap2);
                }

                void **asyncOp = NULL;
                hr = ((PFN_ReqAsync)((void **)*appCap)[8])(appCap, (void **)&asyncOp);
                final_hr = hr;
                if (SUCCEEDED(hr) && asyncOp) {
                    void **asyncInfo = NULL;
                    if (SUCCEEDED(((PFN_QI)((void **)*asyncOp)[0])(asyncOp, &MIC_IID_IAsyncInfo, (void **)&asyncInfo)) && asyncInfo) {
                        int st = 0;
                        for (int wait_ms = 0; wait_ms < 60000; wait_ms += 25) {
                            HRESULT st_hr = ((PFN_GetStatus)((void **)*asyncInfo)[7])(asyncInfo, &st);
                            if (FAILED(st_hr) || st != 0) break; /* 0 = Started */
                            Sleep(25);
                        }
                        InterlockedExchange(&g_mic_req_async_status, (LONG)st);
                        if (st == 1) { /* Completed */
                            int after_status = -1;
                            HRESULT res_hr = ((PFN_GetResults)((void **)*asyncOp)[8])(asyncOp, &after_status);
                            if (SUCCEEDED(res_hr)) {
                                InterlockedExchange(&g_mic_cap_after, (LONG)after_status);
                            }
                            final_hr = res_hr;
                        } else if (st == 3) { /* Error */
                            HRESULT err_hr = E_FAIL;
                            if (SUCCEEDED(((PFN_GetErrCode)((void **)*asyncInfo)[8])(asyncInfo, &err_hr))) {
                                InterlockedExchange(&g_mic_req_hr, (LONG)err_hr);
                                final_hr = err_hr;
                            }
                        }
                        ((PFN_Release)((void **)*asyncInfo)[2])(asyncInfo);
                    }
                    ((PFN_Release)((void **)*asyncOp)[2])(asyncOp);
                }
            }
            ((PFN_Release)((void **)*appCap)[2])(appCap);
        }
        ((PFN_Release)((void **)*factory)[2])(factory);
    }

    InterlockedExchange(&g_mic_cap_hr, (LONG)final_hr);
    if (hClass) pWds(hClass);
    if (hCap) pWds(hCap);
    if (hMsg) pWds(hMsg);
    if (SUCCEEDED(ro_hr)) pRoUninit();
    FreeLibrary(combase);
    InterlockedExchange(&g_mic_consent_state, 2);
    return 0;
}

void jz_mic_request_permission(Jz4740Soc *soc) {
    (void)soc;
    if (InterlockedCompareExchange(&g_mic_consent_state, 1, 0) == 0) {
        g_mic_consent_logged = false;
        HANDLE th = CreateThread(NULL, 0, mic_consent_thread_proc, NULL, 0, NULL);
        if (th) {
            CloseHandle(th);
        } else {
            InterlockedExchange(&g_mic_cap_hr, (LONG)HRESULT_FROM_WIN32(GetLastError()));
            InterlockedExchange(&g_mic_consent_state, 2);
        }
    }
}

static void mic_consent_poll(Jz4740Soc *soc) {
    if (InterlockedCompareExchange(&g_mic_consent_state, 2, 2) != 2) return;
    if (!g_mic_consent_logged) {
        g_mic_consent_logged = true;
        if (soc && soc->log_fn) {
            char mbuf[256];
            snprintf(mbuf, sizeof(mbuf),
                     "[MIC] AppCapability(microphone): before=%ld after=%ld req_status=%ld hr=0x%08lX\n",
                     (long)g_mic_cap_before, (long)g_mic_cap_after,
                     (long)g_mic_req_async_status, (unsigned long)(HRESULT)g_mic_cap_hr);
            soc->log_fn(mbuf);
        }
        if (soc && soc->mic && g_mic_cap_after == 4) {
            JzMic *m = (JzMic *)soc->mic;
            if (m->open_failed) {
                m->open_failed = false;
                m->retry_cycles = 0;
                m->fail_logged = false;
            }
        }
    }
}

static bool mic_try_open_wasapi_device(Jz4740Soc *soc, JzMic *m, IMMDeviceEnumerator *en,
                                       IMMDevice *dev, uint32_t target_rate, HRESULT *out_hr) {
    IAudioClient *ac = NULL;
    HRESULT hr = IMMDevice_Activate(dev, &IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (FAILED(hr) || !ac) {
        *out_hr = hr;
        return false;
    }

    WAVEFORMATEX *mix = NULL;
    hr = IAudioClient_GetMixFormat(ac, &mix);
    if (FAILED(hr) || !mix) {
        *out_hr = FAILED(hr) ? hr : E_FAIL;
        IAudioClient_Release(ac);
        return false;
    }

    bool is_float = false;
    bool is_pcm = false;
    if (mix->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        is_float = true;
    } else if (mix->wFormatTag == WAVE_FORMAT_PCM) {
        is_pcm = true;
    } else if (mix->wFormatTag == WAVE_FORMAT_EXTENSIBLE && mix->cbSize >= 22u) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)mix;
        if (memcmp(&ext->SubFormat, &MIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0) {
            is_float = true;
        } else if (memcmp(&ext->SubFormat, &MIC_KSDATAFORMAT_SUBTYPE_PCM, sizeof(GUID)) == 0) {
            is_pcm = true;
        }
    }

    bool fmt_ok = (mix->nChannels >= 1u) &&
                  ((is_float && mix->wBitsPerSample == 32u) ||
                   (is_pcm && (mix->wBitsPerSample == 16u || mix->wBitsPerSample == 24u || mix->wBitsPerSample == 32u)));
    if (!fmt_ok) {
        *out_hr = AUDCLNT_E_UNSUPPORTED_FORMAT;
        CoTaskMemFree(mix);
        IAudioClient_Release(ac);
        return false;
    }

    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, 0, 1000000, 0, mix, NULL);
    if (FAILED(hr)) {
        *out_hr = hr;
        CoTaskMemFree(mix);
        IAudioClient_Release(ac);
        return false;
    }

    IAudioCaptureClient *cap = NULL;
    hr = IAudioClient_GetService(ac, &IID_IAudioCaptureClient, (void **)&cap);
    if (FAILED(hr) || !cap) {
        *out_hr = FAILED(hr) ? hr : E_FAIL;
        CoTaskMemFree(mix);
        IAudioClient_Release(ac);
        return false;
    }

    hr = IAudioClient_Start(ac);
    if (FAILED(hr)) {
        *out_hr = hr;
        IAudioCaptureClient_Release(cap);
        CoTaskMemFree(mix);
        IAudioClient_Release(ac);
        return false;
    }

    IMMDeviceEnumerator_AddRef(en);
    IMMDevice_AddRef(dev);
    m->use_wasapi = true;
    m->wasapi_enum = en;
    m->wasapi_dev = dev;
    m->wasapi_client = ac;
    m->wasapi_capture = cap;
    m->wasapi_bits = mix->wBitsPerSample;
    m->wasapi_is_float = is_float;
    m->rate = target_rate;
    m->hw_rate = mix->nSamplesPerSec;
    m->hw_channels = mix->nChannels;
    m->open_failed = false;
    m->fail_logged = false;
    m->retry_cycles = 0;
    m->idle_cycles = 0;
    m->rs_phase = 0;
    m->rs_prev_l = 0;
    m->rs_prev_r = 0;

    if (soc->log_fn) {
        char mbuf[256];
        snprintf(mbuf, sizeof(mbuf),
                 "[MIC] Opened WASAPI mic (hw_rate=%u target_rate=%u ch=%u bits=%u float=%u)\n",
                 m->hw_rate, target_rate, m->hw_channels, m->wasapi_bits, m->wasapi_is_float ? 1u : 0u);
        soc->log_fn(mbuf);
    }
    CoTaskMemFree(mix);
    *out_hr = S_OK;
    return true;
}

static bool mic_open_wasapi(Jz4740Soc *soc, JzMic *m, uint32_t target_rate, HRESULT *out_hr) {
    *out_hr = E_FAIL;
    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                                  &IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr) || !en) {
        *out_hr = hr;
        return false;
    }

    static const ERole roles[2] = {eConsole, eCommunications};
    for (int r = 0; r < 2; r++) {
        IMMDevice *dev = NULL;
        hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eCapture, roles[r], &dev);
        if (SUCCEEDED(hr) && dev) {
            bool ok = mic_try_open_wasapi_device(soc, m, en, dev, target_rate, out_hr);
            IMMDevice_Release(dev);
            if (ok) {
                IMMDeviceEnumerator_Release(en);
                return true;
            }
        } else {
            *out_hr = hr;
        }
    }

    IMMDeviceCollection *col = NULL;
    hr = IMMDeviceEnumerator_EnumAudioEndpoints(en, eCapture, DEVICE_STATE_ACTIVE, &col);
    if (SUCCEEDED(hr) && col) {
        UINT cnt = 0;
        IMMDeviceCollection_GetCount(col, &cnt);
        for (UINT i = 0; i < cnt; i++) {
            IMMDevice *dev = NULL;
            if (SUCCEEDED(IMMDeviceCollection_Item(col, i, &dev)) && dev) {
                bool ok = mic_try_open_wasapi_device(soc, m, en, dev, target_rate, out_hr);
                IMMDevice_Release(dev);
                if (ok) {
                    IMMDeviceCollection_Release(col);
                    IMMDeviceEnumerator_Release(en);
                    return true;
                }
            }
        }
        IMMDeviceCollection_Release(col);
    }

    IMMDeviceEnumerator_Release(en);
    return false;
}

static void mic_ring_push_stereo(JzMic *m, const uint8_t *data, uint32_t nbytes, uint16_t hw_channels);

static void mic_convert_and_push_wasapi(JzMic *m, const uint8_t *src, uint32_t frames, DWORD flags) {
    if (!m || !m->ring || frames == 0u) return;
    uint16_t ch = m->hw_channels ? m->hw_channels : 1u;
    uint32_t bytes_per_sample = (uint32_t)(m->wasapi_bits / 8u);
    uint32_t frame_stride = (uint32_t)ch * bytes_per_sample;
    bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !src;

    int16_t tmp[512]; /* 256 stereo frames */
    uint32_t done = 0;
    while (done < frames) {
        uint32_t batch = frames - done;
        if (batch > 256u) batch = 256u;
        if (silent) {
            memset(tmp, 0, batch * 4u);
        } else {
            for (uint32_t i = 0; i < batch; i++) {
                const uint8_t *fptr = src + (done + i) * frame_stride;
                int16_t lr[2] = {0, 0};
                uint16_t copy_ch = (ch >= 2u) ? 2u : 1u;
                for (uint16_t c = 0; c < copy_ch; c++) {
                    const uint8_t *sptr = fptr + (uint32_t)c * bytes_per_sample;
                    int16_t s16 = 0;
                    if (m->wasapi_is_float && m->wasapi_bits == 32u) {
                        float fv;
                        memcpy(&fv, sptr, 4);
                        if (fv > 1.0f) fv = 1.0f;
                        else if (fv < -1.0f) fv = -1.0f;
                        s16 = (int16_t)(fv * 32767.0f);
                    } else if (m->wasapi_bits == 16u) {
                        s16 = (int16_t)((uint16_t)sptr[0] | ((uint16_t)sptr[1] << 8));
                    } else if (m->wasapi_bits == 24u) {
                        s16 = (int16_t)((uint16_t)sptr[1] | ((uint16_t)sptr[2] << 8));
                    } else if (m->wasapi_bits == 32u) {
                        int32_t s32;
                        memcpy(&s32, sptr, 4);
                        s16 = (int16_t)(s32 >> 16);
                    }
                    lr[c] = s16;
                    int32_t a = (s16 < 0) ? -(int32_t)s16 : (int32_t)s16;
                    if (a > m->peak_seen) m->peak_seen = a;
                }
                if (ch == 1u) lr[1] = lr[0];
                tmp[i * 2u + 0u] = lr[0];
                tmp[i * 2u + 1u] = lr[1];
            }
        }
        mic_ring_push_stereo(m, (const uint8_t *)tmp, batch * 4u, 2u);
        done += batch;
    }
    m->captured_frames += frames;
}

static void mic_ring_push_stereo(JzMic *m, const uint8_t *data, uint32_t nbytes, uint16_t hw_channels) {
    if (!m || !m->ring || !data) return;
    if (m->hw_rate != 0u && m->rate != 0u && m->hw_rate != m->rate) {
        uint32_t in_frames = (hw_channels == 1u) ? (nbytes / 2u) : (nbytes / 4u);
        if (in_frames == 0u) return;
        uint64_t step = ((uint64_t)m->hw_rate << 16) / m->rate;
        if (step == 0ULL) step = 1ULL;
        uint8_t out_tmp[512];
        uint32_t out_pos = 0;
        while ((m->rs_phase >> 16) < in_frames) {
            uint32_t idx = (uint32_t)(m->rs_phase >> 16);
            uint32_t frac = (uint32_t)(m->rs_phase & 0xFFFFu);
            int16_t l0, r0, l1, r1;
            if (hw_channels == 1u) {
                l1 = (int16_t)((uint16_t)data[idx * 2u] | ((uint16_t)data[idx * 2u + 1u] << 8));
                r1 = l1;
                if (idx == 0u) {
                    l0 = m->rs_prev_l;
                    r0 = m->rs_prev_r;
                } else {
                    l0 = (int16_t)((uint16_t)data[(idx - 1u) * 2u] | ((uint16_t)data[(idx - 1u) * 2u + 1u] << 8));
                    r0 = l0;
                }
            } else {
                l1 = (int16_t)((uint16_t)data[idx * 4u + 0u] | ((uint16_t)data[idx * 4u + 1u] << 8));
                r1 = (int16_t)((uint16_t)data[idx * 4u + 2u] | ((uint16_t)data[idx * 4u + 3u] << 8));
                if (idx == 0u) {
                    l0 = m->rs_prev_l;
                    r0 = m->rs_prev_r;
                } else {
                    l0 = (int16_t)((uint16_t)data[(idx - 1u) * 4u + 0u] | ((uint16_t)data[(idx - 1u) * 4u + 1u] << 8));
                    r0 = (int16_t)((uint16_t)data[(idx - 1u) * 4u + 2u] | ((uint16_t)data[(idx - 1u) * 4u + 3u] << 8));
                }
            }
            int16_t ol = (int16_t)(l0 + ((((int32_t)l1 - (int32_t)l0) * (int32_t)frac) >> 16));
            int16_t or_ = (int16_t)(r0 + ((((int32_t)r1 - (int32_t)r0) * (int32_t)frac) >> 16));
            out_tmp[out_pos + 0u] = (uint8_t)ol;
            out_tmp[out_pos + 1u] = (uint8_t)((uint16_t)ol >> 8);
            out_tmp[out_pos + 2u] = (uint8_t)or_;
            out_tmp[out_pos + 3u] = (uint8_t)((uint16_t)or_ >> 8);
            out_pos += 4u;
            if (out_pos == sizeof(out_tmp)) {
                if (m->ring_count + out_pos > MIC_RING_BYTES) {
                    uint32_t drop = ((m->ring_count + out_pos - MIC_RING_BYTES) + 3u) & ~3u;
                    if (drop > m->ring_count) drop = m->ring_count & ~3u;
                    m->ring_r = (m->ring_r + drop) % MIC_RING_BYTES;
                    m->ring_count -= drop;
                }
                mic_ring_push_bytes(m, out_tmp, out_pos);
                out_pos = 0;
            }
            m->rs_phase += step;
        }
        if (out_pos > 0u) {
            if (m->ring_count + out_pos > MIC_RING_BYTES) {
                uint32_t drop = ((m->ring_count + out_pos - MIC_RING_BYTES) + 3u) & ~3u;
                if (drop > m->ring_count) drop = m->ring_count & ~3u;
                m->ring_r = (m->ring_r + drop) % MIC_RING_BYTES;
                m->ring_count -= drop;
            }
            mic_ring_push_bytes(m, out_tmp, out_pos);
        }
        m->rs_phase -= ((uint64_t)in_frames << 16);
        if (hw_channels == 1u) {
            m->rs_prev_l = (int16_t)((uint16_t)data[(in_frames - 1u) * 2u] | ((uint16_t)data[(in_frames - 1u) * 2u + 1u] << 8));
            m->rs_prev_r = m->rs_prev_l;
        } else {
            m->rs_prev_l = (int16_t)((uint16_t)data[(in_frames - 1u) * 4u + 0u] | ((uint16_t)data[(in_frames - 1u) * 4u + 1u] << 8));
            m->rs_prev_r = (int16_t)((uint16_t)data[(in_frames - 1u) * 4u + 2u] | ((uint16_t)data[(in_frames - 1u) * 4u + 3u] << 8));
        }
        return;
    }
    if (hw_channels == 1u) {
        uint32_t frames = nbytes / 2u;
        if (frames == 0) return;
        uint32_t stereo_bytes = frames * 4u;
        if (stereo_bytes >= MIC_RING_BYTES) {
            uint32_t skip_frames = frames - (MIC_RING_BYTES / 4u);
            data += skip_frames * 2u;
            frames = MIC_RING_BYTES / 4u;
            stereo_bytes = MIC_RING_BYTES;
            m->ring_r = 0;
            m->ring_w = 0;
            m->ring_count = 0;
        } else if (m->ring_count + stereo_bytes > MIC_RING_BYTES) {
            uint32_t drop = ((m->ring_count + stereo_bytes - MIC_RING_BYTES) + 3u) & ~3u;
            if (drop > m->ring_count) drop = m->ring_count & ~3u;
            m->ring_r = (m->ring_r + drop) % MIC_RING_BYTES;
            m->ring_count -= drop;
        }
        uint8_t tmp[512];
        uint32_t done = 0;
        while (done < frames) {
            uint32_t batch = frames - done;
            if (batch > 128u) batch = 128u;
            for (uint32_t i = 0; i < batch; i++) {
                uint8_t s0 = data[(done + i) * 2u + 0u];
                uint8_t s1 = data[(done + i) * 2u + 1u];
                tmp[i * 4u + 0u] = s0;
                tmp[i * 4u + 1u] = s1;
                tmp[i * 4u + 2u] = s0;
                tmp[i * 4u + 3u] = s1;
            }
            mic_ring_push_bytes(m, tmp, batch * 4u);
            done += batch;
        }
    } else {
        uint32_t stereo_bytes = nbytes & ~3u;
        if (stereo_bytes == 0) return;
        if (stereo_bytes >= MIC_RING_BYTES) {
            data += stereo_bytes - MIC_RING_BYTES;
            stereo_bytes = MIC_RING_BYTES;
            m->ring_r = 0;
            m->ring_w = 0;
            m->ring_count = 0;
        } else if (m->ring_count + stereo_bytes > MIC_RING_BYTES) {
            uint32_t drop = ((m->ring_count + stereo_bytes - MIC_RING_BYTES) + 3u) & ~3u;
            if (drop > m->ring_count) drop = m->ring_count & ~3u;
            m->ring_r = (m->ring_r + drop) % MIC_RING_BYTES;
            m->ring_count -= drop;
        }
        mic_ring_push_bytes(m, data, stereo_bytes);
    }
}

static void mic_update_winmm_peak(JzMic *m, const uint8_t *data, uint32_t nbytes) {
    if (!m || !data || nbytes < 2u) return;
    uint32_t samples = nbytes / 2u;
    for (uint32_t i = 0; i < samples; i++) {
        int16_t s = (int16_t)((uint16_t)data[i * 2u] | ((uint16_t)data[i * 2u + 1u] << 8));
        int32_t a = (s < 0) ? -(int32_t)s : (int32_t)s;
        if (a > m->peak_seen) m->peak_seen = a;
    }
    uint32_t bps = (m->hw_channels == 1u) ? 2u : 4u;
    m->captured_frames += nbytes / bps;
}

static void mic_poll(Jz4740Soc *soc) {
    JzMic *m = (JzMic *)soc->mic;
    if (!mic_is_open(m)) return;

    if (m->use_wasapi && m->wasapi_capture) {
        for (;;) {
            UINT32 pkt_frames = 0;
            HRESULT hr = IAudioCaptureClient_GetNextPacketSize(m->wasapi_capture, &pkt_frames);
            if (FAILED(hr)) {
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    mic_close_hw(m);
                }
                break;
            }
            if (pkt_frames == 0u) break;

            BYTE *data = NULL;
            UINT32 num_frames = 0;
            DWORD flags = 0;
            hr = IAudioCaptureClient_GetBuffer(m->wasapi_capture, &data, &num_frames, &flags, NULL, NULL);
            if (FAILED(hr)) {
                if (hr == AUDCLNT_E_DEVICE_INVALIDATED) {
                    mic_close_hw(m);
                }
                break;
            }
            if (num_frames > 0u) {
                mic_convert_and_push_wasapi(m, data, num_frames, flags);
            }
            IAudioCaptureClient_ReleaseBuffer(m->wasapi_capture, num_frames);
        }
    } else if (m->hwi) {
        for (int i = 0; i < MIC_SLOTS; i++) {
            if (m->hdrs[i].dwFlags & WHDR_DONE) {
                if (m->hdrs[i].dwBytesRecorded > 0) {
                    mic_update_winmm_peak(m, m->bufs[i], m->hdrs[i].dwBytesRecorded);
                    mic_ring_push_stereo(m, m->bufs[i], m->hdrs[i].dwBytesRecorded, m->hw_channels);
                }
                m->hdrs[i].dwBytesRecorded = 0;
                m->hdrs[i].dwFlags &= ~WHDR_DONE;
                if (waveInAddBuffer(m->hwi, &m->hdrs[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
                    if (!(m->hdrs[i].dwFlags & WHDR_PREPARED)) {
                        memset(&m->hdrs[i], 0, sizeof(WAVEHDR));
                        m->hdrs[i].lpData = (LPSTR)m->bufs[i];
                        m->hdrs[i].dwBufferLength = (DWORD)m->buf_bytes;
                        if (waveInPrepareHeader(m->hwi, &m->hdrs[i], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
                            waveInAddBuffer(m->hwi, &m->hdrs[i], sizeof(WAVEHDR));
                        }
                    }
                }
            }
        }
    }

    if (!m->live_audio_logged && m->peak_seen > 0 && soc->log_fn) {
        m->live_audio_logged = true;
        char mbuf[160];
        snprintf(mbuf, sizeof(mbuf),
                 "[MIC] Live microphone signal detected (peak=%d, frames=%llu)\n",
                 (int)m->peak_seen, (unsigned long long)m->captured_frames);
        soc->log_fn(mbuf);
    }
}

static bool mic_ensure_open(Jz4740Soc *soc, uint32_t rate) {
    if (!soc->audio_enabled) return false;
    if (!soc->mic) {
        JzMic *nm = (JzMic *)calloc(1, sizeof(JzMic));
        if (!nm) return false;
        nm->ring = (uint8_t *)malloc(MIC_RING_BYTES);
        if (!nm->ring) {
            free(nm);
            return false;
        }
        soc->mic = nm;
    }
    mic_consent_poll(soc);
    if (InterlockedCompareExchange(&g_mic_consent_state, 0, 0) == 0) {
        jz_mic_request_permission(soc);
    }

    JzMic *m = (JzMic *)soc->mic;
    if (mic_is_open(m) && m->rate == rate) {
        if (m->idle_cycles >= 33600000u) {
            mic_poll(soc);
            m->ring_r = 0;
            m->ring_w = 0;
            m->ring_count = 0;
        }
        m->idle_cycles = 0;
        return true;
    }
    if (m->open_failed && m->retry_cycles > 0 && m->rate == rate) {
        return false;
    }

    mic_close_hw(m);

    HRESULT wasapi_hr = E_FAIL;
    if (mic_open_wasapi(soc, m, rate, &wasapi_hr)) {
        return true;
    }

    UINT num_devs = waveInGetNumDevs();
    UINT cand_devs[5];
    int cand_dev_cnt = 0;
    cand_devs[cand_dev_cnt++] = WAVE_MAPPER;
    for (UINT d = 0; d < num_devs && d < 4u; d++) {
        cand_devs[cand_dev_cnt++] = d;
    }

    uint32_t cand_rates[4];
    int cand_rate_cnt = 0;
    cand_rates[cand_rate_cnt++] = rate;
    static const uint32_t fallback_rates[3] = {48000u, 44100u, 16000u};
    for (int i = 0; i < 3; i++) {
        if (fallback_rates[i] != rate) {
            cand_rates[cand_rate_cnt++] = fallback_rates[i];
        }
    }

    UINT opened_dev = WAVE_MAPPER;
    uint32_t opened_rate = rate;
    uint16_t ch_opened = 0;
    MMRESULT last_err = MMSYSERR_NOERROR;
    static const uint16_t try_ch[2] = {2u, 1u};

    for (int di = 0; di < cand_dev_cnt && !m->hwi; di++) {
        for (int ri = 0; ri < cand_rate_cnt && !m->hwi; ri++) {
            for (int t = 0; t < 2; t++) {
                WAVEFORMATEX wfx;
                memset(&wfx, 0, sizeof(wfx));
                wfx.wFormatTag      = WAVE_FORMAT_PCM;
                wfx.nChannels       = try_ch[t];
                wfx.nSamplesPerSec  = cand_rates[ri];
                wfx.wBitsPerSample  = 16;
                wfx.nBlockAlign     = (WORD)(try_ch[t] * 2u);
                wfx.nAvgBytesPerSec = cand_rates[ri] * wfx.nBlockAlign;
                last_err = waveInOpen(&m->hwi, cand_devs[di], &wfx, 0, 0, CALLBACK_NULL);
                if (last_err == MMSYSERR_NOERROR) {
                    opened_dev = cand_devs[di];
                    opened_rate = cand_rates[ri];
                    ch_opened = try_ch[t];
                    break;
                }
                m->hwi = NULL;
            }
        }
    }

    if (!m->hwi) {
        m->rate = rate;
        m->open_failed = true;
        m->retry_cycles = 336000000u * 3u;
        if (soc->log_fn && (!m->fail_logged || m->last_fail_err != last_err || m->last_fail_devs != num_devs)) {
            char mbuf[320];
            snprintf(mbuf, sizeof(mbuf),
                     "[MIC] Mic open failed (rate=%u, devs=%u, winmm_err=%u, wasapi_hr=0x%08lX, cap=%ld->%ld req_st=%ld req_hr=0x%08lX) - using silence fallback\n",
                     rate, (unsigned)num_devs, (unsigned)last_err, (unsigned long)wasapi_hr,
                     (long)g_mic_cap_before, (long)g_mic_cap_after,
                     (long)g_mic_req_async_status, (unsigned long)(HRESULT)g_mic_cap_hr);
            soc->log_fn(mbuf);
            if (wasapi_hr == (HRESULT)0x80010108L || wasapi_hr == (HRESULT)0x80070005L) {
                soc->log_fn("[MIC] Windows denied microphone access for t900_emu.exe (check Privacy & security -> Microphone -> Let desktop apps access your microphone / per-app consent).\n");
            }
            m->fail_logged = true;
            m->last_fail_err = last_err;
            m->last_fail_devs = num_devs;
        }
        return false;
    }

    m->use_wasapi = false;
    m->rate = rate;
    m->hw_rate = opened_rate;
    m->hw_channels = ch_opened;
    m->open_failed = false;
    m->fail_logged = false;
    m->retry_cycles = 0;
    m->idle_cycles = 0;
    m->rs_phase = 0;
    m->rs_prev_l = 0;
    m->rs_prev_r = 0;

    uint32_t slot_frames = opened_rate / 50u;
    if (slot_frames < 128u) slot_frames = 128u;
    if (slot_frames > 2048u) slot_frames = 2048u;
    m->buf_bytes = (size_t)slot_frames * (size_t)ch_opened * 2u;

    for (int i = 0; i < MIC_SLOTS; i++) {
        if (m->caps[i] < m->buf_bytes) {
            uint8_t *nb = (uint8_t *)realloc(m->bufs[i], m->buf_bytes);
            if (!nb) {
                mic_close_hw(m);
                return false;
            }
            m->bufs[i] = nb;
            m->caps[i] = m->buf_bytes;
        }
        memset(&m->hdrs[i], 0, sizeof(WAVEHDR));
        m->hdrs[i].lpData = (LPSTR)m->bufs[i];
        m->hdrs[i].dwBufferLength = (DWORD)m->buf_bytes;
        if (waveInPrepareHeader(m->hwi, &m->hdrs[i], sizeof(WAVEHDR)) == MMSYSERR_NOERROR) {
            waveInAddBuffer(m->hwi, &m->hdrs[i], sizeof(WAVEHDR));
        }
    }
    waveInStart(m->hwi);

    if (soc->log_fn) {
        WAVEINCAPSA caps;
        const char *dev_name = "default";
        if (waveInGetDevCapsA(opened_dev, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            dev_name = caps.szPname;
        }
        char mbuf[256];
        snprintf(mbuf, sizeof(mbuf),
                 "[MIC] Opened system mic \"%s\" (dev=0x%X hw_rate=%u target_rate=%u hw_ch=%u slot_bytes=%zu)\n",
                 dev_name, (unsigned)opened_dev, opened_rate, rate, ch_opened, m->buf_bytes);
        soc->log_fn(mbuf);
    }
    return true;
}

static void mic_fill_dma(Jz4740Soc *soc, uint8_t *dst, uint32_t nbytes, uint32_t iss) {
    mic_poll(soc);
    JzMic *m = (JzMic *)soc->mic;
    if (mic_is_open(m) && m->ring && m->ring_count >= 4u) {
        if (iss == 0u) {
            uint32_t frames = nbytes / 2u;
            uint32_t f = 0;
            for (; f < frames && m->ring_count >= 4u; f++) {
                uint32_t r = m->ring_r;
                int16_t l = (int16_t)((uint16_t)m->ring[r] | ((uint16_t)m->ring[r + 1u] << 8));
                int16_t rv = (int16_t)((uint16_t)m->ring[r + 2u] | ((uint16_t)m->ring[r + 3u] << 8));
                m->ring_r = (r + 4u) % MIC_RING_BYTES;
                m->ring_count -= 4u;
                dst[f * 2u + 0u] = (uint8_t)(l >> 8);
                dst[f * 2u + 1u] = (uint8_t)(rv >> 8);
            }
            if (f * 2u < nbytes) {
                memset(dst + f * 2u, 0, nbytes - f * 2u);
            }
        } else {
            uint32_t avail = m->ring_count & ~3u;
            uint32_t want = nbytes & ~3u;
            uint32_t take = avail < want ? avail : want;
            if (take > 0) {
                uint32_t first = MIC_RING_BYTES - m->ring_r;
                if (first > take) first = take;
                memcpy(dst, m->ring + m->ring_r, first);
                if (take > first) {
                    memcpy(dst + first, m->ring, take - first);
                }
                m->ring_r = (m->ring_r + take) % MIC_RING_BYTES;
                m->ring_count -= take;
            }
            if (take < nbytes) {
                memset(dst + take, 0, nbytes - take);
            }
        }
    } else {
        memset(dst, 0, nbytes);
    }
}

static void mic_tick(Jz4740Soc *soc, uint32_t cycles, bool rx_active) {
    mic_consent_poll(soc);
    JzMic *m = (JzMic *)soc->mic;
    if (!m) return;
    if (m->open_failed && m->retry_cycles > 0) {
        m->retry_cycles = (m->retry_cycles > cycles) ? (m->retry_cycles - cycles) : 0u;
    }
    if (!mic_is_open(m)) return;
    m->poll_cycles += cycles;
    if (m->poll_cycles >= 336000u) {
        m->poll_cycles = 0;
        mic_poll(soc);
    }
    if (rx_active) {
        m->idle_cycles = 0;
    } else {
        m->idle_cycles += cycles;
        if (m->idle_cycles >= 168000000u) {
            mic_close_hw(m);
        }
    }
}

int jz_mic_self_test(Jz4740Soc *soc, uint32_t rate, uint32_t duration_ms) {
    if (!soc) return 1;
    soc->audio_enabled = true;
    jz_mic_request_permission(soc);
    for (int w = 0; w < 80; w++) {
        mic_consent_poll(soc);
        if (InterlockedCompareExchange(&g_mic_consent_state, 0, 0) == 2) break;
        Sleep(50);
    }
    mic_consent_poll(soc);
    if (InterlockedCompareExchange(&g_mic_consent_state, 0, 0) != 2 && soc->log_fn) {
        soc->log_fn("[MIC] Self-test: AppCapability consent request still pending after 4000ms.\n");
    }
    if (!mic_ensure_open(soc, rate)) {
        return 2;
    }
    uint32_t elapsed = 0;
    while (elapsed < duration_ms) {
        Sleep(15);
        elapsed += 15u;
        mic_poll(soc);
    }
    JzMic *m = (JzMic *)soc->mic;
    if (soc->log_fn && m) {
        char mbuf[256];
        snprintf(mbuf, sizeof(mbuf),
                 "[MIC] Self-test result: backend=%s captured_frames=%llu ring_bytes=%u peak=%d\n",
                 m->use_wasapi ? "WASAPI" : "WinMM",
                 (unsigned long long)m->captured_frames, m->ring_count, (int)m->peak_seen);
        soc->log_fn(mbuf);
    }
    return (m && m->captured_frames > 0u) ? 0 : 3;
}

static void record_mmio(Jz4740Soc *soc, uint32_t paddr, bool is_write, uint32_t val) {
    uint32_t pc = soc->cpu ? soc->cpu->pc : 0;
    for (int i = 0; i < soc->mmio_stat_count; i++) {
        if (soc->mmio_stats[i].paddr == paddr) {
            if (is_write) soc->mmio_stats[i].writes++;
            else soc->mmio_stats[i].reads++;
            soc->mmio_stats[i].last_pc = pc;
            soc->mmio_stats[i].last_val = val;
            return;
        }
    }
    if (soc->mmio_stat_count < MAX_MMIO_LOG) {
        MmioStat *st = &soc->mmio_stats[soc->mmio_stat_count++];
        st->paddr = paddr;
        st->reads = is_write ? 0 : 1;
        st->writes = is_write ? 1 : 0;
        st->last_pc = pc;
        st->last_val = val;
        if (soc->verbose_mmio) {
            fprintf(stderr, "[MMIO] first %s 0x%08X = 0x%08X @ PC=0x%08X\n",
                    is_write ? "W" : "R", paddr, val, pc);
        }
    }
}

bool jz_init(Jz4740Soc *soc, MipsCpu *cpu, const char *uart_log_path, bool verbose_mmio) {
    init_rgb565_lut();
    memset(soc, 0, sizeof(*soc));
    soc->ram = (uint8_t *)calloc(1, JZ_RAM_SIZE + 16u);
    if (!soc->ram) return false;
    soc->cpu = cpu;
    soc->verbose_mmio = verbose_mmio;

    soc->cpm_regs[0x00 / 4] = 0x00000000;
    soc->cpm_regs[0x10 / 4] = (1u << 10) | (1u << 8); /* CPPCR: PLLS=1, PLLEN=1 */
    soc->rtc_regs[0x00 / 4] = (1u << 7);              /* RTCCR: WRDY=1 */
    soc->rtc_regs[0x04 / 4] = (uint32_t)time(NULL);   /* RTCSR: current host time */
    soc->tcu_tmr = 0xFFFFFFFFu;
    soc->gpio_dat[1] = (1u << 31);                    /* PB31 high = power key released */
    soc->gpio_dat[2] = (1u << 12) | (1u << 18) | (1u << 23) | (1u << 24); /* PC12/PC18=battery mode (not charging), PC23/PC24=key matrix idle */
    soc->gpio_dat[3] = 0x20000000u;                   /* PD29 high = power key released */
    soc->pca9555_state = 0xFFFFu;                     /* all keys released, USB/SD absent */
    soc->hc595_latch = 0x07u;
    soc->key_matrix_state = 0xFFFFu;                  /* all 2x7 matrix keys released */
    soc->i2c_regs[0x08 / 4] = 0x04u;                  /* I2C_SR: TEND=1 */
    soc->icdc_regs[4] = 0x55u;                        /* ICDC reg 4: 22050 Hz default DAC & ADC rate */
    soc->lcdc_regs[0x18 / 4] = 240u;                  /* LCDDAH: 0..240 */
    soc->lcdc_regs[0x1C / 4] = 320u;                  /* LCDDAV: 0..320 */

    if (uart_log_path) {
        soc->uart_log = fopen(uart_log_path, "wb");
    }
    return true;
}

void jz_destroy(Jz4740Soc *soc) {
    audio_destroy(soc);
    mic_destroy(soc);
    if (soc->uart_log) {
        fclose(soc->uart_log);
        soc->uart_log = NULL;
    }
    free(soc->ram);
    soc->ram = NULL;
}

static uint32_t mmio_read32(Jz4740Soc *soc, uint32_t paddr) {
    uint32_t val = 0;

    if (paddr >= 0x10000000u && paddr < 0x10000080u) { /* CPM */
        uint32_t off = paddr - 0x10000000u;
        val = soc->cpm_regs[off >> 2];
        if (off == 0x10) val |= (1u << 10);
    } else if (paddr >= 0x10001000u && paddr < 0x10001020u) { /* INTC */
        uint32_t off = paddr - 0x10001000u;
        if (off == 0x00) val = soc->intc_icsr;
        else if (off == 0x04) val = soc->intc_icmr;
        else if (off == 0x10) val = soc->intc_icsr & ~soc->intc_icmr;
    } else if (paddr >= 0x10002000u && paddr < 0x10002100u) { /* TCU */
        uint32_t off = paddr - 0x10002000u;
        if (off == 0x10) val = soc->tcu_ter;
        else if (off == 0x20) val = soc->tcu_tfr;
        else if (off == 0x30) val = soc->tcu_tmr;
        else if (off == 0xF0) val = soc->tcu_tsr;
        else if (off == 0xF4) val = soc->tcu_tstr;
        else if (off >= 0x40 && off < 0xC0) {
            int ch = (off - 0x40) >> 4;
            int r  = off & 0xF;
            if (r == 0x0) val = soc->tcu_tdfr[ch];
            else if (r == 0x4) val = soc->tcu_tdhr[ch];
            else if (r == 0x8) val = soc->tcu_tcnt[ch];
            else if (r == 0xC) val = soc->tcu_tcsr[ch];
        }
    } else if (paddr >= 0x10003000u && paddr < 0x10003040u) { /* RTC */
        uint32_t off = paddr - 0x10003000u;
        val = soc->rtc_regs[off >> 2];
        if (off == 0x00) val |= (1u << 7);
    } else if (paddr >= 0x10010000u && paddr < 0x10010600u) { /* GPIO */
        int port = (paddr - 0x10010000u) >> 8;
        uint32_t off = paddr & 0xFFu;
        if (off == 0x00 || off == 0x10) {
            val = soc->gpio_dat[port];
            if (port == 1) {
                if (soc->power_hold_cycles > 0) val &= ~(1u << 31);
                else val |= (1u << 31);
            }
            if (port == 2) {
                val &= ~((1u << 23) | (1u << 24));
                uint32_t col = soc->hc595_latch & 7u;
                if (col < 7u) {
                    if ((soc->key_matrix_state >> col) & 1u) val |= (1u << 23);
                    if ((soc->key_matrix_state >> (col + 7u)) & 1u) val |= (1u << 24);
                } else {
                    if ((soc->key_matrix_state & 0x007Fu) == 0x007Fu) val |= (1u << 23);
                    if ((soc->key_matrix_state & 0x3F80u) == 0x3F80u) val |= (1u << 24);
                }
            }
        }
        else if (off == 0x20) val = soc->gpio_im[port];
        else if (off == 0x30) val = soc->gpio_pe[port];
        else if (off == 0x40) val = soc->gpio_fun[port];
        else if (off == 0x50) val = soc->gpio_sel[port];
        else if (off == 0x60) val = soc->gpio_dir[port];
        else if (off == 0x70) val = soc->gpio_trg[port];
        else if (off == 0x80) val = soc->gpio_flg[port];
    } else if (paddr >= 0x10020000u && paddr < 0x100200C0u) { /* AIC + JZ4750 ICDC */
        uint32_t off = paddr - 0x10020000u;
        if (off == 0xA4u) {
            val = soc->aic_regs[off >> 2] & ~(1u << 16); /* RGWR always ready (0) */
        } else if (off == 0xA8u) {
            val = (uint32_t)soc->icdc_regs[soc->icdc_reg_addr & 0x1Fu];
        } else {
            val = soc->aic_regs[off >> 2];
        }
    } else if (paddr >= 0x10021000u && paddr < 0x10021040u) { /* MSC0 */
        val = soc->msc_regs[(paddr - 0x10021000u) >> 2];
    } else if (paddr >= 0x10030000u && paddr < 0x10030040u) { /* UART0 */
        uint32_t off = paddr - 0x10030000u;
        if (off == 0x00) val = (soc->uart_lcr & 0x80) ? soc->uart_dll : 0;
        else if (off == 0x04) val = (soc->uart_lcr & 0x80) ? soc->uart_dlm : soc->uart_ier;
        else if (off == 0x08) val = 0x01;
        else if (off == 0x0C) val = soc->uart_lcr;
        else if (off == 0x10) val = soc->uart_mcr;
        else if (off == 0x14) val = 0x60;
        else if (off == 0x18) val = 0x00;
    } else if (paddr >= 0x10042000u && paddr < 0x10042040u) { /* I2C */
        uint32_t off = paddr - 0x10042000u;
        val = soc->i2c_regs[off >> 2];
    } else if (paddr >= 0x10070000u && paddr < 0x10070040u) { /* SADC */
        uint32_t off = paddr - 0x10070000u;
        if (off == 0x18) {
            if ((soc->sadc_tch_phase++ & 1u) == 0u) {
                val = 0x80000000u | ((uint32_t)soc->touch_y_adc << 16) | (uint32_t)soc->touch_x_adc;
            } else {
                val = (2500u << 16) | 500u; /* Z2 - Z1 = 2000 > 20 */
            }
        } else if (off == 0x1C) {
            val = 0x0F00u; /* Full battery (>3430) to prevent firmware low-battery volume cap */
        } else {
            val = soc->sadc_regs[off >> 2];
        }
    } else if (paddr >= 0x13010000u && paddr < 0x13010200u) {
        val = soc->emc_regs[(paddr - 0x13010000u) >> 2];
    } else if (paddr >= 0x13020000u && paddr < 0x13020400u) {
        val = soc->dmac_regs[(paddr - 0x13020000u) >> 2];
    } else if (paddr >= 0x13040000u && paddr < 0x13040400u) {
        val = soc->udc_regs[(paddr - 0x13040000u) >> 2];
    } else if (paddr >= 0x13050000u && paddr < 0x13050100u) {
        val = soc->lcdc_regs[(paddr - 0x13050000u) >> 2];
    } else if (paddr >= 0x13080000u && paddr < 0x13080080u) {
        val = soc->ipu_regs[(paddr - 0x13080000u) >> 2];
    }

    record_mmio(soc, paddr, false, val);
    return val;
}

static inline uint8_t clamp_u8(int v) {
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

static void ipu_execute(Jz4740Soc *soc) {
    uint32_t d_fmt      = soc->ipu_regs[0x08 / 4];
    uint32_t y_addr     = soc->ipu_regs[0x0C / 4] & 0x1FFFFFFFu;
    uint32_t u_addr     = soc->ipu_regs[0x10 / 4] & 0x1FFFFFFFu;
    uint32_t v_addr     = soc->ipu_regs[0x14 / 4] & 0x1FFFFFFFu;
    uint32_t in_gs      = soc->ipu_regs[0x18 / 4];
    uint32_t y_stride   = soc->ipu_regs[0x1C / 4];
    uint32_t uv_stride  = soc->ipu_regs[0x20 / 4];
    uint32_t out_addr   = soc->ipu_regs[0x24 / 4] & 0x1FFFFFFFu;
    uint32_t out_gs     = soc->ipu_regs[0x28 / 4];
    uint32_t out_stride = soc->ipu_regs[0x2C / 4];

    uint32_t in_fmt  = d_fmt & 3u;
    uint32_t out_fmt = (d_fmt >> 19) & 3u;
    uint32_t in_w  = (in_gs >> 16) & 0xFFFu;
    uint32_t in_h  = in_gs & 0xFFFu;
    uint32_t out_w_bytes = (out_gs >> 16) & 0x1FFFu;
    uint32_t out_h = out_gs & 0xFFFu;
    uint32_t bpp   = (out_fmt == 2u) ? 4u : 2u;
    uint32_t out_w = out_w_bytes / bpp;

    if (in_w == 0 || in_h == 0 || out_w == 0 || out_h == 0) return;
    if (out_w > 1024u || out_h > 1024u) return;
    if (y_addr >= JZ_RAM_SIZE || u_addr >= JZ_RAM_SIZE || v_addr >= JZ_RAM_SIZE || out_addr >= JZ_RAM_SIZE) return;

    uint32_t u_stride = (uv_stride >> 16) & 0xFFFu;
    uint32_t v_stride = uv_stride & 0xFFFu;
    uint32_t cx_shift = (in_fmt == 0u || in_fmt == 1u) ? 1u : (in_fmt == 3u ? 2u : 0u);
    uint32_t cy_shift = (in_fmt == 0u) ? 1u : 0u;

    if (y_stride == 0) y_stride = in_w;
    if (u_stride == 0) u_stride = in_w >> cx_shift;
    if (v_stride == 0) v_stride = in_w >> cx_shift;
    if (out_stride == 0) out_stride = out_w * bpp;

    uint32_t ix_tbl[1024];
    uint32_t cx_tbl[1024];
    for (uint32_t ox = 0; ox < out_w; ox++) {
        uint32_t ix = (ox * in_w) / out_w;
        ix_tbl[ox] = ix;
        cx_tbl[ox] = ix >> cx_shift;
    }
    uint32_t uv_max = (in_w - 1u) >> cx_shift;

    for (uint32_t oy = 0; oy < out_h; oy++) {
        uint32_t iy = (oy * in_h) / out_h;
        uint32_t cy = iy >> cy_shift;
        uint32_t y_row = y_addr + iy * y_stride;
        uint32_t u_row = u_addr + cy * u_stride;
        uint32_t v_row = v_addr + cy * v_stride;
        uint32_t o_row = out_addr + oy * out_stride;
        if (y_row + in_w > JZ_RAM_SIZE || o_row + out_w * bpp > JZ_RAM_SIZE) break;

        const uint8_t *y_ptr = soc->ram + y_row;
        const uint8_t *u_ptr = (u_row + uv_max < JZ_RAM_SIZE) ? (soc->ram + u_row) : NULL;
        const uint8_t *v_ptr = (v_row + uv_max < JZ_RAM_SIZE) ? (soc->ram + v_row) : NULL;

        if (out_fmt == 2u) {
            uint32_t *dst32 = (uint32_t *)(soc->ram + o_row);
            for (uint32_t ox = 0; ox < out_w; ox++) {
                int yv = (int)y_ptr[ix_tbl[ox]];
                uint32_t cx = cx_tbl[ox];
                int uv = u_ptr ? (int)u_ptr[cx] : 128;
                int vv = v_ptr ? (int)v_ptr[cx] : 128;
                int c = yv - 16, d = uv - 128, e = vv - 128;
                uint8_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
                uint8_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
                uint8_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);
                dst32[ox] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
            }
        } else if (out_fmt == 0u) {
            uint16_t *dst16 = (uint16_t *)(soc->ram + o_row);
            for (uint32_t ox = 0; ox < out_w; ox++) {
                int yv = (int)y_ptr[ix_tbl[ox]];
                uint32_t cx = cx_tbl[ox];
                int uv = u_ptr ? (int)u_ptr[cx] : 128;
                int vv = v_ptr ? (int)v_ptr[cx] : 128;
                int c = yv - 16, d = uv - 128, e = vv - 128;
                uint8_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
                uint8_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
                uint8_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);
                dst16[ox] = (uint16_t)(((r >> 3) << 10) | ((g >> 3) << 5) | (b >> 3));
            }
        } else {
            uint16_t *dst16 = (uint16_t *)(soc->ram + o_row);
            for (uint32_t ox = 0; ox < out_w; ox++) {
                int yv = (int)y_ptr[ix_tbl[ox]];
                uint32_t cx = cx_tbl[ox];
                int uv = u_ptr ? (int)u_ptr[cx] : 128;
                int vv = v_ptr ? (int)v_ptr[cx] : 128;
                int c = yv - 16, d = uv - 128, e = vv - 128;
                uint8_t r = clamp_u8((298 * c + 409 * e + 128) >> 8);
                uint8_t g = clamp_u8((298 * c - 100 * d - 208 * e + 128) >> 8);
                uint8_t b = clamp_u8((298 * c + 516 * d + 128) >> 8);
                dst16[ox] = (uint16_t)(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
            }
        }
    }

    soc->ipu_frames++;
    if (soc->ipu_frames == 1 && soc->log_fn) {
        char ibuf[160];
        snprintf(ibuf, sizeof(ibuf), "[IPU] Frame #1 %ux%u -> %ux%u fmt=0x%X ctrl=0x%X out=0x%08X\n",
                 in_w, in_h, out_w, out_h, d_fmt, soc->ipu_regs[0], out_addr);
        soc->log_fn(ibuf);
    }
}

static void gpio_update_irq(Jz4740Soc *soc, int port) {
    if (port < 0 || port >= 6) return;
    uint32_t irq_bit = 1u << (16 - port);
    if ((soc->gpio_flg[port] & ~soc->gpio_im[port]) != 0) soc->intc_icsr |= irq_bit;
    else soc->intc_icsr &= ~irq_bit;
}

void jz_set_hw_key(Jz4740Soc *soc, uint32_t key, bool down, bool auto_release) {
    if (!soc || key >= 14u) return;
    uint16_t bit = (uint16_t)(1u << key);
    if (down) {
        soc->key_matrix_state &= (uint16_t)~bit;
        if (auto_release) {
            soc->key_release_mask |= bit;
            soc->key_release_cycles = 60000000u; /* ~180ms @ 336MHz for T900 2x50ms debounce */
        }
    } else {
        soc->key_matrix_state |= bit;
        soc->key_release_mask &= (uint16_t)~bit;
    }
    uint32_t pin_bit = (key < 7u) ? (1u << 23) : (1u << 24);
    if ((soc->gpio_im[2] & pin_bit) == 0) {
        soc->gpio_flg[2] |= pin_bit;
        gpio_update_irq(soc, 2);
    }
}

void jz_press_power_key(Jz4740Soc *soc, uint32_t hold_cycles) {
    if (!soc) return;
    soc->gpio_dat[1] &= ~(1u << 31); /* PB31 LOW = power key pressed */
    soc->power_hold_cycles = hold_cycles ? hold_cycles : 600000000u;
    if ((soc->gpio_im[1] & (1u << 31)) == 0) {
        soc->gpio_flg[1] |= (1u << 31);
        gpio_update_irq(soc, 1);
    }
}

static uint8_t i2c_read_slave(Jz4740Soc *soc) {
    if (soc->i2c_dev_addr == 0x24u) {
        if ((soc->i2c_reg_addr & 1u) == 0u) return (uint8_t)(soc->pca9555_state & 0xFFu);
        return (uint8_t)((soc->pca9555_state >> 8) & 0xFFu);
    }
    return 0xFFu;
}

static void sadc_update_irq(Jz4740Soc *soc) {
    uint32_t state = soc->sadc_regs[0x0C / 4] & 0x1Fu;
    uint32_t ctrl  = soc->sadc_regs[0x08 / 4] & 0x1Fu;
    if ((state & ~ctrl) != 0) soc->intc_icsr |= (1u << 18);
    else soc->intc_icsr &= ~(1u << 18);
}

static void tcu_update_irq(Jz4740Soc *soc) {
    uint32_t active = soc->tcu_tfr & ~soc->tcu_tmr;
    if (active & 0x00010001u) soc->intc_icsr |= (1u << 23);
    else soc->intc_icsr &= ~(1u << 23);
    if (active & 0x003E003Eu) soc->intc_icsr |= (1u << 21);
    else soc->intc_icsr &= ~(1u << 21);
}

void jz_set_touch(Jz4740Soc *soc, bool down, int sx, int sy) {
    if (!soc) return;
    if (sx < 0) sx = 0; if (sx > 319) sx = 319;
    if (sy < 0) sy = 0; if (sy > 239) sy = 239;
    uint16_t x_adc = (uint16_t)(302 + sy * 3250 / 220);
    uint16_t y_adc = (uint16_t)(3907 - sx * 3200 / 300);

    uint32_t nxt = (soc->sadc_q_w + 1u) & (SADC_TOUCH_Q_CAP - 1u);
    if (nxt == soc->sadc_q_r) {
        /* Queue full: coalesce into latest entry if both are move/down, else drop oldest */
        uint32_t prev = (soc->sadc_q_w - 1u) & (SADC_TOUCH_Q_CAP - 1u);
        if (down && soc->sadc_q[prev].down) {
            soc->sadc_q[prev].x_adc = x_adc;
            soc->sadc_q[prev].y_adc = y_adc;
            return;
        }
        soc->sadc_q_r = (soc->sadc_q_r + 1u) & (SADC_TOUCH_Q_CAP - 1u);
    }
    soc->sadc_q[soc->sadc_q_w].down  = down;
    soc->sadc_q[soc->sadc_q_w].x_adc = x_adc;
    soc->sadc_q[soc->sadc_q_w].y_adc = y_adc;
    soc->sadc_q_w = nxt;
}

static void mmio_write32(Jz4740Soc *soc, uint32_t paddr, uint32_t val) {
    record_mmio(soc, paddr, true, val);

    if (paddr >= 0x10000000u && paddr < 0x10000080u) { /* CPM */
        uint32_t off = paddr - 0x10000000u;
        soc->cpm_regs[off >> 2] = val;
        if (off == 0x10) soc->cpm_regs[off >> 2] |= (1u << 10);
    } else if (paddr >= 0x10001000u && paddr < 0x10001020u) { /* INTC */
        uint32_t off = paddr - 0x10001000u;
        if (off == 0x04) soc->intc_icmr = val;
        else if (off == 0x08) soc->intc_icmr |= val;
        else if (off == 0x0C) soc->intc_icmr &= ~val;
    } else if (paddr >= 0x10002000u && paddr < 0x10002100u) { /* TCU / WDT */
        uint32_t off = paddr - 0x10002000u;
        if (off == 0x04 && (val & 1u)) { /* WDT_TCER: enable watchdog */
            if (soc->cpu && soc->cpu->pc >= 0x8001CB30u && soc->cpu->pc <= 0x8001CBD0u) {
                if (soc->log_fn) soc->log_fn("[EMU] Firmware PowerOff (WDT) triggered\n");
                soc->cpu->halted = true;
            }
        }
        else if (off == 0x14) soc->tcu_ter |= val;
        else if (off == 0x18) soc->tcu_ter &= ~val;
        else if (off == 0x24) { soc->tcu_tfr |= val; tcu_update_irq(soc); }
        else if (off == 0x28) { soc->tcu_tfr &= ~val; tcu_update_irq(soc); }
        else if (off == 0x34) { soc->tcu_tmr |= val; tcu_update_irq(soc); }
        else if (off == 0x38) { soc->tcu_tmr &= ~val; tcu_update_irq(soc); }
        else if (off == 0xF4) soc->tcu_tsr |= val;
        else if (off == 0xF8) soc->tcu_tsr &= ~val;
        else if (off >= 0x40 && off < 0xC0) {
            int ch = (off - 0x40) >> 4;
            int r  = off & 0xF;
            if (r == 0x0) soc->tcu_tdfr[ch] = val;
            else if (r == 0x4) soc->tcu_tdhr[ch] = val;
            else if (r == 0x8) soc->tcu_tcnt[ch] = val;
            else if (r == 0xC) soc->tcu_tcsr[ch] = val;
        }
    } else if (paddr >= 0x10003000u && paddr < 0x10003040u) { /* RTC */
        uint32_t off = paddr - 0x10003000u;
        soc->rtc_regs[off >> 2] = val;
        if (off == 0x20 && (val & 1u)) { /* RTC_HCR: Hibernate / Power-Off */
            if (soc->log_fn) soc->log_fn("[EMU] RTC Hibernate / Power-Off triggered\n");
            if (soc->cpu) soc->cpu->halted = true;
        }
    } else if (paddr >= 0x10010000u && paddr < 0x10010600u) { /* GPIO */
        int port = (paddr - 0x10010000u) >> 8;
        uint32_t off = paddr & 0xFFu;
        uint32_t prev_c = soc->gpio_dat[2];
        uint32_t prev_d = soc->gpio_dat[3];
        if (off == 0x14) {
            soc->gpio_dat[port] |= val;
            if (soc->gpio_flg[port] & val) {
                soc->gpio_flg[port] &= ~val;
                gpio_update_irq(soc, port);
            }
        }
        else if (off == 0x18) soc->gpio_dat[port] &= ~val;
        else if (off == 0x24) { soc->gpio_im[port] |= val; gpio_update_irq(soc, port); }
        else if (off == 0x28) { soc->gpio_im[port] &= ~val; gpio_update_irq(soc, port); }
        else if (off == 0x34) soc->gpio_pe[port] |= val;
        else if (off == 0x38) soc->gpio_pe[port] &= ~val;
        else if (off == 0x44) soc->gpio_fun[port] |= val;
        else if (off == 0x48) soc->gpio_fun[port] &= ~val;
        else if (off == 0x54) soc->gpio_sel[port] |= val;
        else if (off == 0x58) soc->gpio_sel[port] &= ~val;
        else if (off == 0x64) soc->gpio_dir[port] |= val;
        else if (off == 0x68) soc->gpio_dir[port] &= ~val;
        else if (off == 0x74) soc->gpio_trg[port] |= val;
        else if (off == 0x78) soc->gpio_trg[port] &= ~val;
        else if (off == 0x88) { soc->gpio_flg[port] &= ~val; gpio_update_irq(soc, port); }

        if (port == 3 && (prev_d & (1u << 25)) == 0 && (soc->gpio_dat[3] & (1u << 25)) != 0) {
            uint8_t ser = (uint8_t)((soc->gpio_dat[2] >> 31) & 1u);
            soc->hc595_shift = (uint8_t)((soc->hc595_shift >> 1) | (ser << 7));
        }
        if (port == 2 && (prev_c & (1u << 30)) == 0 && (soc->gpio_dat[2] & (1u << 30)) != 0) {
            soc->hc595_latch = soc->hc595_shift;
        }
    } else if (paddr >= 0x10020000u && paddr < 0x100200C0u) { /* AIC + JZ4750 ICDC */
        uint32_t off = paddr - 0x10020000u;
        if (off == 0xA4u) { /* ICDC_RGADW */
            uint8_t raddr = (uint8_t)((val >> 8) & 0x1Fu);
            soc->icdc_reg_addr = raddr;
            if (val & (1u << 16)) { /* RGWR=1: commit write */
                soc->icdc_regs[raddr] = (uint8_t)(val & 0xFFu);
            }
            soc->aic_regs[off >> 2] = val & ~(1u << 16);
        } else {
            soc->aic_regs[off >> 2] = val;
        }
    } else if (paddr >= 0x10021000u && paddr < 0x10021040u) { /* MSC0 */
        uint32_t off = paddr - 0x10021000u;
        if (off == 0x00) {
            soc->msc_regs[0] = val;
            if (val & 0x08u) soc->msc_regs[0x04 / 4] = 0x00000040u;
            if (val & 0x04u) {
                soc->msc_regs[0x04 / 4] = 0x00000902u;
                soc->msc_regs[0x28 / 4] |= 0x0004u;
            }
        } else if (off == 0x28) {
            soc->msc_regs[0x28 / 4] &= ~val;
        } else {
            soc->msc_regs[off >> 2] = val;
        }
    } else if (paddr >= 0x10030000u && paddr < 0x10030040u) { /* UART0 */
        uint32_t off = paddr - 0x10030000u;
        if (off == 0x00) {
            if (soc->uart_lcr & 0x80) soc->uart_dll = (uint8_t)val;
            else {
                uint8_t ch = (uint8_t)val;
                if (soc->uart_log) fputc(ch, soc->uart_log);
                soc->uart_bytes++;
            }
        } else if (off == 0x04) {
            if (soc->uart_lcr & 0x80) soc->uart_dlm = (uint8_t)val;
            else soc->uart_ier = (uint8_t)val;
        } else if (off == 0x08) soc->uart_fcr = (uint8_t)val;
        else if (off == 0x0C) soc->uart_lcr = (uint8_t)val;
        else if (off == 0x10) soc->uart_mcr = (uint8_t)val;
    } else if (paddr >= 0x10042000u && paddr < 0x10042040u) { /* I2C */
        uint32_t off = paddr - 0x10042000u;
        if (off == 0x00) { /* I2C_DR */
            soc->i2c_regs[0] = val & 0xFFu;
        } else if (off == 0x04) { /* I2C_CR */
            soc->i2c_regs[1] = val & ~0x0Cu; /* STA/STO self-clearing */
            if (val & 0x08u) { /* STA */
                soc->i2c_tx_phase = 0;
                soc->i2c_rx_mode = false;
            } else if (soc->i2c_rx_mode) {
                /* Entering RX byte phase: supply slave data and raise DRF */
                soc->i2c_regs[0] = i2c_read_slave(soc);
                soc->i2c_regs[0x08 / 4] = 0x06u; /* DRF=1, TEND=1, ACKF=0 */
                soc->i2c_reg_addr++;
            }
            if (val & 0x04u) { /* STO */
                soc->i2c_rx_mode = false;
                soc->i2c_tx_phase = 0;
            }
        } else if (off == 0x08) { /* I2C_SR */
            if (val & 0x02u) { /* CPU set DRF -> TX byte in I2C_DR */
                uint8_t dr = (uint8_t)soc->i2c_regs[0];
                if (soc->i2c_tx_phase == 0) {
                    soc->i2c_dev_addr = (uint8_t)(dr >> 1);
                    soc->i2c_rx_mode = (dr & 1u) != 0;
                    soc->i2c_tx_phase = 1;
                } else if (soc->i2c_tx_phase == 1) {
                    soc->i2c_reg_addr = dr;
                    soc->i2c_tx_phase = 2;
                }
                soc->i2c_regs[0x08 / 4] = 0x04u; /* TX complete: DRF=0, TEND=1, ACKF=0 */
            } else {
                soc->i2c_regs[0x08 / 4] = (val & ~0x02u) | 0x04u;
            }
        } else {
            soc->i2c_regs[off >> 2] = val;
        }
    } else if (paddr >= 0x10070000u && paddr < 0x10070040u) { /* SADC */
        uint32_t off = paddr - 0x10070000u;
        if (off == 0x00) {
            soc->sadc_regs[0] = val;
            if (val & 0x02u) soc->sadc_regs[0x0C / 4] |= 0x02u; /* VBAT ready */
            if (val & 0x01u) soc->sadc_regs[0x0C / 4] |= 0x01u; /* AUX ready */
        } else if (off == 0x0C) {
            soc->sadc_regs[0x0C / 4] &= ~val;
        } else {
            soc->sadc_regs[off >> 2] = val;
        }
        sadc_update_irq(soc);
    } else if (paddr >= 0x13010000u && paddr < 0x13010200u) {
        soc->emc_regs[(paddr - 0x13010000u) >> 2] = val;
    } else if (paddr >= 0x13020000u && paddr < 0x13020400u) { /* DMAC */
        uint32_t off = paddr - 0x13020000u;
        uint32_t prev = soc->dmac_regs[off >> 2];
        soc->dmac_regs[off >> 2] = val;
        if (off < 0xC0u && (off & 0x1Fu) == 0x10u) { /* DCSR (+0x10) */
            uint32_t ch = off >> 5;
            if ((val & 0x08u) == 0) {
                soc->dmac_regs[0x304 / 4] &= ~(1u << ch);
                if ((soc->dmac_regs[0x304 / 4] & 0x3Fu) == 0) soc->intc_icsr &= ~(1u << 29);
            }
            if (!(prev & 1u) && (val & 1u) && !(val & 8u)) { /* CTE 0->1, TT=0 */
                uint32_t base = ch * (0x20u / 4u);
                uint32_t dtar = soc->dmac_regs[base + 1];
                if (dtar == 0x10020034u) { /* AIC_DR (I2S TX FIFO) */
                    uint32_t dsar = soc->dmac_regs[base + 0] & 0x1FFFFFFFu;
                    uint32_t dtcr = soc->dmac_regs[base + 2] & 0x00FFFFFFu;
                    uint32_t dcmd = soc->dmac_regs[base + 5];
                    static const uint32_t ds_bytes[8] = {4, 1, 2, 16, 32, 4, 4, 4};
                    uint32_t unit = ds_bytes[(dcmd >> 8) & 7u];
                    uint32_t nbytes = dtcr * unit;
                    if (nbytes > 0 && dsar + nbytes <= JZ_RAM_SIZE) {
                        uint8_t icdc_r4 = soc->icdc_regs[4];
                        uint32_t aic_cr = soc->aic_regs[0x04 / 4];
                        uint32_t rate = icdc_rate_tbl[icdc_r4 & 0x0Fu];
                        uint16_t channels = (aic_cr & (1u << 11)) ? 1u : 2u; /* AICCR.M2S (bit 11) */
                        uint32_t samples = nbytes / (channels * 2u);
                        soc->audio_chunks++;
                        if (soc->log_fn && (soc->audio_chunks == 1 ||
                            (soc->audio && (((JzAudio *)soc->audio)->last_logged_rate != rate ||
                                            ((JzAudio *)soc->audio)->last_logged_ch != channels)))) {
                            char abuf[160];
                            snprintf(abuf, sizeof(abuf),
                                     "[AUDIO] ch=%u rate=%u channels=%u bytes=%u dcmd=0x%08X aic_cr=0x%08X icdc_r4=0x%02X\n",
                                     ch, rate, channels, nbytes, dcmd, aic_cr, (unsigned)icdc_r4);
                            soc->log_fn(abuf);
                        }
                        audio_submit(soc, soc->ram + dsar, nbytes, rate, channels);
                        uint32_t r = rate ? rate : 22050u;
                        uint64_t chunk_cyc = (uint64_t)samples * 336000000ULL / r;
                        uint32_t chunk_ms = (uint32_t)((uint64_t)samples * 1000ULL / r);
                        if (chunk_ms >= 100u) soc->audio_max_pending = 2u;
                        else if (chunk_ms >= 40u) soc->audio_max_pending = 3u;
                        else soc->audio_max_pending = 4u;
                        bool hw_audio_ok = (soc->audio_enabled && soc->audio && ((JzAudio *)soc->audio)->hwo != NULL);
                        if (hw_audio_ok) {
                            soc->dmac_audio_cycles[ch] = 32768u;
                        } else {
                            if (chunk_cyc < 32768ULL) chunk_cyc = 32768ULL;
                            if (chunk_cyc > 60000000ULL) chunk_cyc = 60000000ULL;
                            soc->dmac_audio_cycles[ch] = (uint32_t)chunk_cyc;
                        }
                        if (soc->audio) {
                            ((JzAudio *)soc->audio)->last_logged_rate = rate;
                            ((JzAudio *)soc->audio)->last_logged_ch = channels;
                        }
                    }
                } else if (soc->dmac_regs[base + 0] == 0x10020034u) { /* AIC_DR (I2S RX FIFO) */
                    uint32_t dtar_phys = dtar & 0x1FFFFFFFu;
                    uint32_t dtcr = soc->dmac_regs[base + 2] & 0x00FFFFFFu;
                    uint32_t dcmd = soc->dmac_regs[base + 5];
                    static const uint32_t ds_bytes[8] = {4, 1, 2, 16, 32, 4, 4, 4};
                    uint32_t unit = ds_bytes[(dcmd >> 8) & 7u];
                    uint32_t nbytes = dtcr * unit;
                    if (nbytes > 0 && dtar_phys + nbytes <= JZ_RAM_SIZE) {
                        uint8_t icdc_r4 = soc->icdc_regs[4];
                        uint32_t aic_cr = soc->aic_regs[0x04 / 4];
                        uint32_t rate = icdc_rate_tbl[(icdc_r4 >> 4) & 0x0Fu];
                        uint32_t iss = (aic_cr >> 16) & 7u;
                        uint32_t frame_bytes = (iss == 0u) ? 2u : 4u;
                        uint32_t frames = nbytes / frame_bytes;
                        soc->mic_chunks++;
                        if (soc->log_fn && (soc->mic_chunks == 1 ||
                            (soc->mic && (((JzMic *)soc->mic)->last_logged_rate != rate ||
                                          ((JzMic *)soc->mic)->last_logged_iss != iss)))) {
                            char mbuf[160];
                            snprintf(mbuf, sizeof(mbuf),
                                     "[MIC] ch=%u rate=%u iss=%u m2s=%u bytes=%u dcmd=0x%08X aic_cr=0x%08X icdc_r4=0x%02X\n",
                                     ch, rate, iss, (aic_cr >> 11) & 1u, nbytes, dcmd, aic_cr, (unsigned)icdc_r4);
                            soc->log_fn(mbuf);
                        }
                        bool hw_mic_ok = mic_ensure_open(soc, rate);
                        if (soc->mic) {
                            ((JzMic *)soc->mic)->last_logged_rate = rate;
                            ((JzMic *)soc->mic)->last_logged_iss = iss;
                        }
                        uint32_t r = rate ? rate : 16000u;
                        uint64_t chunk_cyc = (uint64_t)frames * 336000000ULL / r;
                        if (chunk_cyc < 32768ULL) chunk_cyc = 32768ULL;
                        if (chunk_cyc > 60000000ULL) chunk_cyc = 60000000ULL;
                        if (hw_mic_ok) {
                            soc->dmac_audio_cycles[ch] = (uint32_t)(chunk_cyc + 33600000ULL);
                            soc->dmac_mic_min_cycles[ch] = 32768u;
                        } else {
                            soc->dmac_audio_cycles[ch] = (uint32_t)chunk_cyc;
                            soc->dmac_mic_min_cycles[ch] = 0u;
                        }
                    }
                } else {
                    /* Memory-to-Memory DMAC transfer */
                    uint32_t dsar_raw = soc->dmac_regs[base + 0];
                    uint32_t dtar_raw = dtar;
                    uint32_t dtcr     = soc->dmac_regs[base + 2] & 0x00FFFFFFu;
                    uint32_t dcmd     = soc->dmac_regs[base + 5];
                    static const uint32_t ds_bytes[8] = {4, 1, 2, 16, 32, 4, 4, 4};
                    uint32_t unit   = ds_bytes[(dcmd >> 8) & 7u];
                    uint32_t nbytes = dtcr * unit;
                    bool sai = (dcmd & (1u << 23)) != 0;
                    bool dai = (dcmd & (1u << 22)) != 0;
                    if (nbytes > 0 && dsar_raw < JZ_RAM_SIZE && dtar_raw < JZ_RAM_SIZE) {
                        if (sai && dai) {
                            if ((uint64_t)dsar_raw + nbytes <= JZ_RAM_SIZE &&
                                (uint64_t)dtar_raw + nbytes <= JZ_RAM_SIZE) {
                                memmove(soc->ram + dtar_raw, soc->ram + dsar_raw, nbytes);
                            }
                        } else if (!sai && dai) {
                            /* Fixed source fill (e.g. memset via DMA) */
                            if ((uint64_t)dsar_raw + unit <= JZ_RAM_SIZE &&
                                (uint64_t)dtar_raw + nbytes <= JZ_RAM_SIZE) {
                                for (uint32_t k = 0; k < dtcr; k++) {
                                    memcpy(soc->ram + dtar_raw + k * unit, soc->ram + dsar_raw, unit);
                                }
                            }
                        }
                    }
                }
            }
        }
    } else if (paddr >= 0x13040000u && paddr < 0x13040400u) {
        soc->udc_regs[(paddr - 0x13040000u) >> 2] = val;
    } else if (paddr >= 0x13050000u && paddr < 0x13050100u) {
        uint32_t off = paddr - 0x13050000u;
        soc->lcdc_regs[off >> 2] = val;
        if (off == 0x00 || off == 0x08 || off == 0x18 || off == 0x1C || off == 0x40 || off == 0x50) {
            fprintf(stderr, "[LCDC] reg+0x%02X = 0x%08X @ PC=0x%08X\n",
                    off, val, soc->cpu ? soc->cpu->pc : 0);
        }
    } else if (paddr >= 0x13080000u && paddr < 0x13080080u) {
        uint32_t off = paddr - 0x13080000u;
        soc->ipu_regs[off >> 2] = val;
        if (off == 0x00) {
            if (val & 0x40u) {
                /* JZ4750/JZ4755 IPU_RST (bit 6): reset leaves OUT_END=1 (ready); clear IPU_RST, IPU_RUN */
                soc->ipu_regs[0x04 / 4] |= 1u;
                soc->ipu_regs[0] &= ~0x42u;
            } else if (val & 0x02u) {
                /* JZ4750/JZ4755 IPU_RUN (bit 1): execute frame conversion and set OUT_END */
                ipu_execute(soc);
                soc->ipu_regs[0x04 / 4] |= 1u;
            }
        }
    }
}

static inline bool vaddr_to_ram(uint32_t vaddr, uint32_t *ram_off) {
    uint32_t p = vaddr & 0x1FFFFFFFu;
    if (vaddr >= 0x80000000u && vaddr < 0xC0000000u) {
        if (p < JZ_RAM_SIZE) { *ram_off = p; return true; }
    } else if (vaddr < JZ_RAM_SIZE) {
        *ram_off = vaddr;
        return true;
    }
    return false;
}

static inline bool vaddr_to_mmio(uint32_t vaddr, uint32_t *paddr) {
    if (vaddr >= 0xB0000000u && vaddr < 0xB4000000u) {
        *paddr = vaddr & 0x1FFFFFFFu;
        return true;
    }
    return false;
}

uint8_t jz_read8(void *bus, uint32_t vaddr) {
    Jz4740Soc *soc = (Jz4740Soc *)bus;
    uint32_t off;
    if (vaddr_to_ram(vaddr, &off)) return soc->ram[off];
    uint32_t paddr;
    if (vaddr_to_mmio(vaddr, &paddr)) {
        uint32_t w = mmio_read32(soc, paddr & ~3u);
        return (uint8_t)(w >> ((paddr & 3u) * 8));
    }
    return 0;
}

uint16_t jz_read16(void *bus, uint32_t vaddr) {
    Jz4740Soc *soc = (Jz4740Soc *)bus;
    uint32_t off;
    if (vaddr_to_ram(vaddr, &off)) {
        return (uint16_t)soc->ram[off] | ((uint16_t)soc->ram[off + 1] << 8);
    }
    uint32_t paddr;
    if (vaddr_to_mmio(vaddr, &paddr)) {
        uint32_t w = mmio_read32(soc, paddr & ~3u);
        return (uint16_t)(w >> ((paddr & 2u) * 8));
    }
    return 0;
}

uint32_t jz_read32(void *bus, uint32_t vaddr) {
    Jz4740Soc *soc = (Jz4740Soc *)bus;
    uint32_t off;
    if (vaddr_to_ram(vaddr, &off)) {
        return (uint32_t)soc->ram[off]
             | ((uint32_t)soc->ram[off + 1] << 8)
             | ((uint32_t)soc->ram[off + 2] << 16)
             | ((uint32_t)soc->ram[off + 3] << 24);
    }
    uint32_t paddr;
    if (vaddr_to_mmio(vaddr, &paddr)) return mmio_read32(soc, paddr);
    return 0;
}

void jz_write8(void *bus, uint32_t vaddr, uint8_t val) {
    Jz4740Soc *soc = (Jz4740Soc *)bus;
    uint32_t off;
    if (vaddr_to_ram(vaddr, &off)) { soc->ram[off] = val; return; }
    uint32_t paddr;
    if (vaddr_to_mmio(vaddr, &paddr)) {
        uint32_t lane = paddr & 3u;
        if (lane == 0u) {
            mmio_write32(soc, paddr, val);
        } else {
            uint32_t aligned = paddr & ~3u;
            uint32_t cur = mmio_read32(soc, aligned);
            uint32_t shift = lane * 8u;
            cur = (cur & ~(0xFFu << shift)) | ((uint32_t)val << shift);
            mmio_write32(soc, aligned, cur);
        }
    }
}

void jz_write16(void *bus, uint32_t vaddr, uint16_t val) {
    Jz4740Soc *soc = (Jz4740Soc *)bus;
    uint32_t off;
    if (vaddr_to_ram(vaddr, &off)) {
        soc->ram[off]     = (uint8_t)val;
        soc->ram[off + 1] = (uint8_t)(val >> 8);
        return;
    }
    uint32_t paddr;
    if (vaddr_to_mmio(vaddr, &paddr)) {
        uint32_t lane = paddr & 2u;
        if (lane == 0u) {
            mmio_write32(soc, paddr & ~3u, val);
        } else {
            uint32_t aligned = paddr & ~3u;
            uint32_t cur = mmio_read32(soc, aligned);
            cur = (cur & 0x0000FFFFu) | ((uint32_t)val << 16);
            mmio_write32(soc, aligned, cur);
        }
    }
}

void jz_write32(void *bus, uint32_t vaddr, uint32_t val) {
    Jz4740Soc *soc = (Jz4740Soc *)bus;
    uint32_t off;
    if (vaddr_to_ram(vaddr, &off)) {
        soc->ram[off]     = (uint8_t)val;
        soc->ram[off + 1] = (uint8_t)(val >> 8);
        soc->ram[off + 2] = (uint8_t)(val >> 16);
        soc->ram[off + 3] = (uint8_t)(val >> 24);
        return;
    }
    uint32_t paddr;
    if (vaddr_to_mmio(vaddr, &paddr)) mmio_write32(soc, paddr, val);
}

void jz_tick(Jz4740Soc *soc, uint32_t cycles) {
    soc->rtc_tick_div += cycles;
    if (soc->rtc_tick_div >= 336000000u) {
        soc->rtc_tick_div -= 336000000u;
        soc->rtc_regs[0x04 / 4]++;
    }

    if (soc->power_hold_cycles > 0) {
        if (soc->power_hold_cycles > cycles) {
            soc->power_hold_cycles -= cycles;
        } else {
            soc->power_hold_cycles = 0;
            soc->gpio_dat[1] |= (1u << 31); /* Release PB31 HIGH */
        }
    }

    if (soc->key_release_mask != 0) {
        if (soc->key_release_cycles > cycles) {
            soc->key_release_cycles -= cycles;
        } else {
            uint16_t rel = soc->key_release_mask;
            soc->key_matrix_state |= rel;
            soc->key_release_mask = 0;
            soc->key_release_cycles = 0;
            if ((rel & 0x007Fu) && (soc->gpio_im[2] & (1u << 23)) == 0) {
                soc->gpio_flg[2] |= (1u << 23);
                gpio_update_irq(soc, 2);
            }
            if ((rel & 0x3F80u) && (soc->gpio_im[2] & (1u << 24)) == 0) {
                soc->gpio_flg[2] |= (1u << 24);
                gpio_update_irq(soc, 2);
            }
        }
    }

    if (soc->sadc_regs[0] & 0x04u) {
        if (soc->sadc_burst_rem > 0) {
            soc->touch_tick += cycles;
            if (soc->touch_tick >= 8000u && (soc->sadc_regs[0x0C / 4] & 0x04u) == 0u) {
                soc->touch_tick = 0;
                soc->sadc_tch_phase = 0;
                soc->sadc_burst_rem--;
                soc->sadc_regs[0x0C / 4] |= 0x04u;
                sadc_update_irq(soc);
            }
        } else if (soc->sadc_q_r != soc->sadc_q_w) {
            SadcTouchEv ev = soc->sadc_q[soc->sadc_q_r];
            soc->sadc_q_r = (soc->sadc_q_r + 1u) & (SADC_TOUCH_Q_CAP - 1u);
            if (ev.down) {
                bool was_down = soc->touch_down;
                soc->touch_down = true;
                soc->touch_x_adc = ev.x_adc;
                soc->touch_y_adc = ev.y_adc;
                soc->touch_tick = 0;
                soc->sadc_tch_phase = 0;
                soc->sadc_burst_rem = 4; /* 1 sample now + 4 rapid follow-up samples = 5-sample burst */
                soc->sadc_regs[0x0C / 4] |= was_down ? 0x04u : 0x14u;
                sadc_update_irq(soc);
            } else if (soc->touch_down) {
                soc->touch_down = false;
                soc->touch_tick = 0;
                soc->sadc_burst_rem = 0;
                soc->sadc_regs[0x0C / 4] |= 0x08u;
                sadc_update_irq(soc);
            }
        } else if (soc->touch_down) {
            soc->touch_tick += cycles;
            if (soc->touch_tick >= 3360000u && (soc->sadc_regs[0x0C / 4] & 0x04u) == 0u) {
                soc->touch_tick = 0;
                soc->sadc_tch_phase = 0;
                soc->sadc_burst_rem = 4;
                soc->sadc_regs[0x0C / 4] |= 0x04u;
                sadc_update_irq(soc);
            }
        }
    }

    for (int ch = 0; ch < 6; ch++) {
        if ((soc->tcu_ter & (1u << ch)) == 0) continue;
        if ((soc->tcu_tsr & (1u << ch)) != 0) continue;
        /* Exact JZ4740 hardware clock ratio: CCLK=336MHz / EXTAL=12MHz = 28 cycles per EXTAL */
        uint32_t pbits = (soc->tcu_tcsr[ch] >> 3) & 7u;
        uint32_t prescale = (pbits <= 5u) ? (1u << (pbits * 2u)) : 1024u;
        uint32_t df = soc->tcu_tdfr[ch];
        uint32_t step_cycles = 28u * prescale;
        uint32_t acc = soc->tcu_cyc_acc[ch] + cycles;
        if (acc < step_cycles) {
            soc->tcu_cyc_acc[ch] = acc;
            continue;
        }
        uint32_t tcu_inc = acc / step_cycles;
        soc->tcu_cyc_acc[ch] = acc - tcu_inc * step_cycles;
        soc->tcu_tcnt[ch] += tcu_inc;
        if (df > 0 && soc->tcu_tcnt[ch] >= df) {
            soc->tcu_tcnt[ch] %= df;
            soc->tcu_tfr |= (1u << ch);
            tcu_update_irq(soc);
        }
    }

    bool mic_rx_active = false;
    for (int ch = 0; ch < 6; ch++) {
        uint32_t base = (uint32_t)ch * (0x20u / 4u);
        uint32_t dcs = soc->dmac_regs[base + 4]; /* DCSR (+0x10) */
        if ((dcs & 1u) && !(dcs & 8u)) { /* CTE=1 && TT=0 */
            uint32_t dtar = soc->dmac_regs[base + 1];
            if (dtar == 0x10020034u) {
                if (soc->dmac_audio_cycles[ch] > cycles) {
                    soc->dmac_audio_cycles[ch] -= cycles;
                    continue;
                }
                soc->dmac_audio_cycles[ch] = 0;
                int max_p = soc->audio_max_pending ? (int)soc->audio_max_pending : 4;
                if (soc->audio_enabled && audio_pending_count(soc) >= max_p) {
                    continue; /* Pace DMAC to WinMM buffer completion */
                }
                uint32_t dcmd = soc->dmac_regs[base + 5]; /* DCMD (+0x14) */
                soc->dmac_regs[base + 2] = 0;
                soc->dmac_regs[base + 4] = dcs | 0x08u; /* TT=1 */
                if (dcmd & 0x02u) {
                    soc->dmac_regs[0x304 / 4] |= (1u << ch); /* DMAC_DIRQP */
                    soc->intc_icsr |= (1u << 29); /* TIE -> INTC IRQ 29 */
                }
                continue;
            }
            if (soc->dmac_regs[base + 0] == 0x10020034u) { /* AIC_DR (I2S RX FIFO) */
                mic_rx_active = true;
                if (soc->dmac_audio_cycles[ch] > cycles) {
                    soc->dmac_audio_cycles[ch] -= cycles;
                } else {
                    soc->dmac_audio_cycles[ch] = 0;
                }
                if (soc->dmac_mic_min_cycles[ch] > cycles) {
                    soc->dmac_mic_min_cycles[ch] -= cycles;
                } else {
                    soc->dmac_mic_min_cycles[ch] = 0;
                }

                uint32_t dtar_phys = dtar & 0x1FFFFFFFu;
                uint32_t dtcr = soc->dmac_regs[base + 2] & 0x00FFFFFFu;
                uint32_t dcmd = soc->dmac_regs[base + 5];
                static const uint32_t ds_bytes[8] = {4, 1, 2, 16, 32, 4, 4, 4};
                uint32_t unit = ds_bytes[(dcmd >> 8) & 7u];
                uint32_t nbytes = dtcr * unit;
                uint32_t iss = (soc->aic_regs[0x04 / 4] >> 16) & 7u;
                uint32_t need_ring = (iss == 0u) ? (nbytes * 2u) : nbytes;
                JzMic *m = (JzMic *)soc->mic;
                bool hw_mic_ok = (soc->audio_enabled && mic_is_open(m));
                if (hw_mic_ok) {
                    if (soc->dmac_mic_min_cycles[ch] > 0u) {
                        continue;
                    }
                    if (soc->dmac_audio_cycles[ch] > 0u) {
                        if (m->ring_count < need_ring) mic_poll(soc);
                        if (m->ring_count < need_ring) continue;
                    }
                } else {
                    if (soc->dmac_audio_cycles[ch] > 0u) {
                        continue;
                    }
                }

                if (nbytes > 0 && dtar_phys + nbytes <= JZ_RAM_SIZE) {
                    mic_fill_dma(soc, soc->ram + dtar_phys, nbytes, iss);
                }
                soc->dmac_regs[base + 2] = 0;
                soc->dmac_regs[base + 4] = dcs | 0x08u; /* TT=1 */
                if (dcmd & 0x02u) {
                    soc->dmac_regs[0x304 / 4] |= (1u << ch); /* DMAC_DIRQP */
                    soc->intc_icsr |= (1u << 29); /* TIE -> INTC IRQ 29 */
                }
                continue;
            }
            uint32_t dtc = soc->dmac_regs[base + 2] & 0x00FFFFFFu; /* DTCR (+0x08) */
            if (dtc > 256u) {
                soc->dmac_regs[base + 2] = dtc - 256u;
            } else {
                uint32_t dcmd = soc->dmac_regs[base + 5]; /* DCMD (+0x14) */
                soc->dmac_regs[base + 2] = 0;
                soc->dmac_regs[base + 4] = dcs | 0x08u; /* TT=1 */
                if (dcmd & 0x02u) {
                    soc->dmac_regs[0x304 / 4] |= (1u << ch); /* DMAC_DIRQP */
                    soc->intc_icsr |= (1u << 29); /* TIE -> INTC IRQ 29 */
                }
            }
        }
    }
    mic_tick(soc, cycles, mic_rx_active);
}

uint8_t jz_get_ip_lines(Jz4740Soc *soc) {
    uint32_t pending = soc->intc_icsr & ~soc->intc_icmr;
    return pending ? 0x01u : 0x00u;
}

void jz_print_summary(Jz4740Soc *soc) {
    fprintf(stderr, "\n=== MMIO Summary (%d unique registers, UART bytes=%llu) ===\n",
            soc->mmio_stat_count, (unsigned long long)soc->uart_bytes);
    int limit = soc->mmio_stat_count < 40 ? soc->mmio_stat_count : 40;
    for (int i = 0; i < limit; i++) {
        MmioStat *st = &soc->mmio_stats[i];
        fprintf(stderr, "  0x%08X  R=%-7u W=%-7u lastVal=0x%08X lastPC=0x%08X\n",
                st->paddr, st->reads, st->writes, st->last_val, st->last_pc);
    }
}

static inline uint32_t ram_u32(Jz4740Soc *soc, uint32_t paddr) {
    if (paddr + 4 > JZ_RAM_SIZE) return 0;
    return (uint32_t)soc->ram[paddr]
         | ((uint32_t)soc->ram[paddr + 1] << 8)
         | ((uint32_t)soc->ram[paddr + 2] << 16)
         | ((uint32_t)soc->ram[paddr + 3] << 24);
}

bool jz_render_fb_bgra(Jz4740Soc *soc, uint32_t *out_bgra, uint32_t *out_w, uint32_t *out_h, uint64_t *out_nonzero) {
    uint32_t dah  = soc->lcdc_regs[0x18 / 4];
    uint32_t dav  = soc->lcdc_regs[0x1C / 4];
    uint32_t ctrl = soc->lcdc_regs[0x30 / 4];
    uint32_t da0  = soc->lcdc_regs[0x40 / 4];

    uint32_t hw_w = (dah & 0x3FFu) - ((dah >> 16) & 0x3FFu);
    uint32_t hw_h = (dav & 0x3FFu) - ((dav >> 16) & 0x3FFu);
    uint32_t bpp_code = ctrl & 7u;
    if (hw_w == 0 || hw_w > 1024 || hw_h == 0 || hw_h > 1024) { hw_w = 240; hw_h = 320; }
    uint32_t w = hw_h; /* 320 landscape */
    uint32_t h = hw_w; /* 240 landscape */

    uint32_t desc_p = da0 & 0x1FFFFFFFu;
    if (desc_p == 0 || desc_p + 16 > JZ_RAM_SIZE) return false;
    uint32_t databuf_p = ram_u32(soc, desc_p + 4) & 0x1FFFFFFFu;
    if (databuf_p == 0 || databuf_p >= JZ_RAM_SIZE) return false;

    uint64_t nonzero = 0;
    uint32_t total = hw_w * hw_h;
    if (bpp_code == 5) {
        if (databuf_p + total * 4u <= JZ_RAM_SIZE) {
            const uint32_t *src = (const uint32_t *)(soc->ram + databuf_p);
            for (uint32_t y = 0; y < h; y++) {
                uint32_t ry = hw_w - 1u - y;
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t px = src[x * hw_w + ry] & 0x00FFFFFFu;
                    if (out_nonzero && px) nonzero++;
                    out_bgra[y * w + x] = px;
                }
            }
        }
    } else {
        if (databuf_p + total * 2u <= JZ_RAM_SIZE) {
            const uint16_t *src = (const uint16_t *)(soc->ram + databuf_p);
            for (uint32_t y = 0; y < h; y++) {
                uint32_t ry = hw_w - 1u - y;
                for (uint32_t x = 0; x < w; x++) {
                    uint32_t c = g_rgb565_lut[src[x * hw_w + ry]];
                    if (out_nonzero && c) nonzero++;
                    out_bgra[y * w + x] = c;
                }
            }
        }
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_nonzero) *out_nonzero = nonzero;
    return true;
}

bool jz_dump_fb_bmp(Jz4740Soc *soc, const char *bmp_path) {
    uint32_t cfg  = soc->lcdc_regs[0x00 / 4];
    uint32_t vat  = soc->lcdc_regs[0x0C / 4];
    uint32_t dah  = soc->lcdc_regs[0x18 / 4];
    uint32_t dav  = soc->lcdc_regs[0x1C / 4];
    uint32_t ctrl = soc->lcdc_regs[0x30 / 4];
    uint32_t da0  = soc->lcdc_regs[0x40 / 4];
    uint32_t da1  = soc->lcdc_regs[0x50 / 4];
    fprintf(stderr, "[LCDC] CFG=0x%08X VAT=0x%08X DAH=0x%08X DAV=0x%08X CTRL=0x%08X DA0=0x%08X DA1=0x%08X\n",
            cfg, vat, dah, dav, ctrl, da0, da1);

    uint32_t *bgra = (uint32_t *)malloc(320u * 240u * 4u);
    if (!bgra) return false;
    uint32_t w = 320, h = 240;
    uint64_t nonzero = 0;
    if (!jz_render_fb_bgra(soc, bgra, &w, &h, &nonzero)) {
        free(bgra);
        fprintf(stderr, "[LCDC] No valid DMA descriptor (LCDDA0=0x%08X)\n", da0);
        return false;
    }

    uint32_t row_bytes = (w * 3u + 3u) & ~3u;
    uint32_t file_size = 54u + row_bytes * h;
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    hdr[2] = (uint8_t)file_size; hdr[3] = (uint8_t)(file_size >> 8);
    hdr[4] = (uint8_t)(file_size >> 16); hdr[5] = (uint8_t)(file_size >> 24);
    hdr[10] = 54; hdr[14] = 40;
    hdr[18] = (uint8_t)w; hdr[19] = (uint8_t)(w >> 8);
    hdr[22] = (uint8_t)h; hdr[23] = (uint8_t)(h >> 8);
    hdr[26] = 1; hdr[28] = 24;

    FILE *f = fopen(bmp_path, "wb");
    if (!f) { free(bgra); return false; }
    fwrite(hdr, 1, 54, f);

    uint8_t *row = (uint8_t *)calloc(1, row_bytes);
    for (int y = (int)h - 1; y >= 0; y--) {
        memset(row, 0, row_bytes);
        for (uint32_t x = 0; x < w; x++) {
            uint32_t px = bgra[(uint32_t)y * w + x];
            row[x * 3 + 0] = (uint8_t)px;
            row[x * 3 + 1] = (uint8_t)(px >> 8);
            row[x * 3 + 2] = (uint8_t)(px >> 16);
        }
        fwrite(row, 1, row_bytes, f);
    }
    free(row);
    free(bgra);
    fclose(f);
    fprintf(stderr, "[LCDC] Wrote %s (%ux%u, %llu non-black pixels)\n", bmp_path, w, h, (unsigned long long)nonzero);
    return true;
}
