/* audiotest.c -- End-to-end Win32 WASAPI + WinMM audio playback test for PetraOS.
 *
 * Exercises:
 *   1. WASAPI: CoCreateInstance(CLSID_MMDeviceEnumerator), EnumAudioEndpoints,
 *      GetDefaultAudioEndpoint, OpenPropertyStore (FriendlyName),
 *      Activate(IAudioClient), GetMixFormat, GetDevicePeriod, Initialize
 *      (shared + EVENTCALLBACK), SetEventHandle, GetBufferSize,
 *      IAudioRenderClient::GetBuffer/ReleaseBuffer (48 kHz stereo float32 sine),
 *      IAudioClock::GetFrequency/GetPosition, ISimpleAudioVolume.
 *   2. WinMM: waveOutGetNumDevs, waveOutGetDevCapsA, waveOutOpen (44.1 kHz
 *      stereo 16-bit PCM to exercise resampling), waveOutPrepareHeader,
 *      waveOutWrite, waveOutGetPosition, waveOutUnprepareHeader, waveOutClose.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <mmsystem.h>
#include <functiondiscoverykeys_devpkey.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static const GUID MY_CLSID_MMDeviceEnumerator = {
    0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
static const GUID MY_IID_IMMDeviceEnumerator = {
    0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
static const GUID MY_IID_IMMEndpoint = {
    0x1BE09788, 0x6894, 0x4089, {0x85, 0x86, 0x9A, 0x2A, 0x6C, 0x26, 0x5A, 0xC5}};
static const GUID MY_IID_IAudioClient = {
    0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
static const GUID MY_IID_IAudioRenderClient = {
    0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};
static const GUID MY_IID_IAudioClock = {
    0xCD63314F, 0x3FBA, 0x4A1B, {0x81, 0x2C, 0xEF, 0x96, 0x35, 0x87, 0x28, 0xE7}};
static const GUID MY_IID_ISimpleAudioVolume = {
    0x87CE5498, 0x68D6, 0x44E5, {0x92, 0x15, 0x6D, 0xA4, 0x7E, 0xF8, 0x83, 0xD8}};
static const GUID MY_SUBTYPE_IEEE_FLOAT = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

static int test_wasapi(void)
{
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        printf("FAIL: CoInitializeEx hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    IMMDeviceEnumerator *en = NULL;

    hr = CoCreateInstance(&MY_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &MY_IID_IMMDeviceEnumerator, (void **)&en);
    if (FAILED(hr) || !en) {
        printf("FAIL: CoCreateInstance(MMDeviceEnumerator) hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    IMMDeviceCollection *coll = NULL;
    UINT count = 0;

    hr = IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &coll);
    if (SUCCEEDED(hr) && coll) {
        IMMDeviceCollection_GetCount(coll, &count);
        IMMDeviceCollection_Release(coll);
    }

    printf("WASAPI active render endpoints: %u\n", count);

    IMMDevice *dev = NULL;

    hr = IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, eRender, eConsole, &dev);
    if (FAILED(hr) || !dev) {
        printf("FAIL: GetDefaultAudioEndpoint hr=0x%08lx\n", (unsigned long)hr);
        IMMDeviceEnumerator_Release(en);
        return 1;
    }

    LPWSTR id_str = NULL;
    if (SUCCEEDED(IMMDevice_GetId(dev, &id_str)) && id_str) {
        printf("WASAPI default endpoint ID: %ls\n", id_str);
        CoTaskMemFree(id_str);
    }

    IMMEndpoint *endpt = NULL;

    hr = IMMDevice_QueryInterface(dev, &MY_IID_IMMEndpoint, (void **)&endpt);
    if (FAILED(hr) || !endpt) {
        printf("FAIL: QueryInterface(IMMEndpoint) hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    EDataFlow flow = eAll;
    hr = IMMEndpoint_GetDataFlow(endpt, &flow);
    IMMEndpoint_Release(endpt);

    if (FAILED(hr) || flow != eRender) {
        printf("FAIL: IMMEndpoint::GetDataFlow hr=0x%08lx flow=%d\n", (unsigned long)hr, (int)flow);
        return 1;
    }

    IPropertyStore *ps = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &ps)) && ps) {
        PROPVARIANT pv;
        PropVariantInit(&pv);

        if (SUCCEEDED(IPropertyStore_GetValue(ps, &PKEY_Device_FriendlyName, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                printf("WASAPI FriendlyName: %ls\n", pv.pwszVal);
            }

            PropVariantClear(&pv);
        }

        IPropertyStore_Release(ps);
    }

    IAudioClient *ac = NULL;

    hr = IMMDevice_Activate(dev, &MY_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&ac);
    if (FAILED(hr) || !ac) {
        printf("FAIL: Activate(IAudioClient) hr=0x%08lx\n", (unsigned long)hr);
        IMMDevice_Release(dev);
        IMMDeviceEnumerator_Release(en);
        return 1;
    }

    WAVEFORMATEX *wf = NULL;

    hr = IAudioClient_GetMixFormat(ac, &wf);
    if (FAILED(hr) || !wf) {
        printf("FAIL: GetMixFormat hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    printf("WASAPI MixFormat: tag=0x%04x %lu Hz %u ch %u-bit align=%u\n", wf->wFormatTag,
           (unsigned long)wf->nSamplesPerSec, wf->nChannels, wf->wBitsPerSample, wf->nBlockAlign);

    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wf;
        if (memcmp(&ext->SubFormat, &MY_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) != 0) {
            printf("FAIL: WAVEFORMATEXTENSIBLE SubFormat mismatch (packing bug)\n");
            return 1;
        }
    }

    REFERENCE_TIME def_p = 0, min_p = 0;
    IAudioClient_GetDevicePeriod(ac, &def_p, &min_p);
    printf("WASAPI Period: def=%lld min=%lld (100ns)\n", (long long)def_p, (long long)min_p);

    hr = IAudioClient_Initialize(ac, AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                                 400000, 0, wf, NULL);
    if (FAILED(hr)) {
        printf("FAIL: IAudioClient::Initialize hr=0x%08lx\n", (unsigned long)hr);
        CoTaskMemFree(wf);
        return 1;
    }

    HANDLE ev = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!ev) {
        printf("FAIL: CreateEventA\n");
        return 1;
    }

    hr = IAudioClient_SetEventHandle(ac, ev);
    if (FAILED(hr)) {
        printf("FAIL: SetEventHandle hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    UINT32 buf_frames = 0;

    hr = IAudioClient_GetBufferSize(ac, &buf_frames);
    if (FAILED(hr) || buf_frames == 0) {
        printf("FAIL: GetBufferSize hr=0x%08lx buf=%u\n", (unsigned long)hr, buf_frames);
        return 1;
    }

    printf("WASAPI BufferSize: %u frames\n", buf_frames);

    IAudioRenderClient *rc = NULL;

    hr = IAudioClient_GetService(ac, &MY_IID_IAudioRenderClient, (void **)&rc);
    if (FAILED(hr) || !rc) {
        printf("FAIL: GetService(IAudioRenderClient) hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    IAudioClock *clk = NULL;

    hr = IAudioClient_GetService(ac, &MY_IID_IAudioClock, (void **)&clk);
    if (FAILED(hr) || !clk) {
        printf("FAIL: GetService(IAudioClock) hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    UINT64 clk_freq = 0;
    IAudioClock_GetFrequency(clk, &clk_freq);

    ISimpleAudioVolume *vol = NULL;

    hr = IAudioClient_GetService(ac, &MY_IID_ISimpleAudioVolume, (void **)&vol);
    if (SUCCEEDED(hr) && vol) {
        float vf = -1.0f;
        ISimpleAudioVolume_GetMasterVolume(vol, &vf);
        printf("WASAPI SimpleAudioVolume: %.2f\n", vf);
    }

    hr = IAudioClient_Start(ac);
    if (FAILED(hr)) {
        printf("FAIL: Start hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    /* Render ~250 ms of 523.25 Hz (C5) stereo float32 sine wave */
    DWORD t0 = GetTickCount();
    UINT64 total_written = 0;
    double phase = 0.0;
    double step = 2.0 * 3.14159265358979323846 * 523.25 / (double)wf->nSamplesPerSec;
    int wakes = 0;
    while (GetTickCount() - t0 < 250) {
        DWORD w = WaitForSingleObject(ev, 30);
        if (w == WAIT_OBJECT_0) {
            wakes++;
        }

        UINT32 pad = 0;
        if (FAILED(IAudioClient_GetCurrentPadding(ac, &pad))) {
            break;
        }

        UINT32 avail = (pad < buf_frames) ? (buf_frames - pad) : 0;
        if (avail == 0) {
            continue;
        }

        BYTE *dst = NULL;

        hr = IAudioRenderClient_GetBuffer(rc, avail, &dst);
        if (FAILED(hr) || !dst) {
            printf("FAIL: GetBuffer(%u) hr=0x%08lx\n", avail, (unsigned long)hr);
            return 1;
        }

        float *f = (float *)dst;
        for (UINT32 i = 0; i < avail; i++) {
            float s = (float)(0.25 * sin(phase));
            phase += step;
            f[i * 2] = s;
            f[i * 2 + 1] = s;
        }

        hr = IAudioRenderClient_ReleaseBuffer(rc, avail, 0);
        if (FAILED(hr)) {
            printf("FAIL: ReleaseBuffer hr=0x%08lx\n", (unsigned long)hr);
            return 1;
        }

        total_written += avail;
    }

    UINT64 clk_pos = 0;
    IAudioClock_GetPosition(clk, &clk_pos, NULL);
    printf("WASAPI rendered %llu frames (%d event wakes), clock pos=%llu / freq=%llu\n",
           (unsigned long long)total_written, wakes, (unsigned long long)clk_pos,
           (unsigned long long)clk_freq);

    IAudioClient_Stop(ac);

    hr = IAudioClient_Reset(ac);
    if (FAILED(hr)) {
        printf("FAIL: Reset hr=0x%08lx\n", (unsigned long)hr);
        return 1;
    }

    UINT64 pos_reset = 1;
    IAudioClock_GetPosition(clk, &pos_reset, NULL);

    if (pos_reset != 0) {
        printf("FAIL: WASAPI clock position after Reset=%llu (expected 0)\n",
               (unsigned long long)pos_reset);
        return 1;
    }

    printf("WASAPI Reset zeroed clock position ok\n");

    if (vol) {
        ISimpleAudioVolume_Release(vol);
    }

    IAudioClock_Release(clk);
    IAudioRenderClient_Release(rc);
    IAudioClient_Release(ac);
    IMMDevice_Release(dev);
    IMMDeviceEnumerator_Release(en);
    CloseHandle(ev);
    CoTaskMemFree(wf);

    if (total_written == 0) {
        printf("FAIL: WASAPI wrote 0 frames\n");
        return 1;
    }

    if (count > 0 && clk_pos == 0) {
        printf("FAIL: WASAPI clock position stayed 0 despite active endpoint\n");
        return 1;
    }

    return 0;
}

static int test_winmm(void)
{
    UINT ndevs = waveOutGetNumDevs();
    printf("WinMM waveOutGetNumDevs: %u\n", ndevs);

    if (ndevs == 0) {
        printf("SKIP: no WinMM audio devices\n");
        return 0;
    }

    WAVEOUTCAPSA caps;
    memset(&caps, 0, sizeof caps);

    MMRESULT mr = waveOutGetDevCapsA(0, &caps, sizeof caps);
    if (mr != MMSYSERR_NOERROR) {
        printf("FAIL: waveOutGetDevCapsA mr=%u\n", mr);
        return 1;
    }

    printf("WinMM device 0: \"%s\" ch=%u\n", caps.szPname, caps.wChannels);

    /* Open 44100 Hz stereo 16-bit PCM to exercise kernel fixed-point resampler! */
    WAVEFORMATEX wfx;
    memset(&wfx, 0, sizeof wfx);
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = 44100;
    wfx.wBitsPerSample = 16;
    wfx.nBlockAlign = 4;
    wfx.nAvgBytesPerSec = 44100 * 4;

    HWAVEOUT hwo = NULL;

    mr = waveOutOpen(&hwo, WAVE_MAPPER, &wfx, 0, 0, CALLBACK_NULL);
    if (mr != MMSYSERR_NOERROR || !hwo) {
        printf("FAIL: waveOutOpen mr=%u\n", mr);
        return 1;
    }

    const UINT nframes = 44100 / 4; /* 250 ms */

    short *pcm = (short *)malloc((size_t)nframes * 4);
    if (!pcm) {
        return 1;
    }

    double step = 2.0 * 3.14159265358979323846 * 659.25 / 44100.0; /* E5 */
    for (UINT i = 0; i < nframes; i++) {
        short s = (short)(8000.0 * sin(step * (double)i));
        pcm[i * 2] = s;
        pcm[i * 2 + 1] = s;
    }

    WAVEHDR hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.lpData = (LPSTR)pcm;
    hdr.dwBufferLength = nframes * 4;

    mr = waveOutPrepareHeader(hwo, &hdr, sizeof hdr);
    if (mr != MMSYSERR_NOERROR) {
        printf("FAIL: waveOutPrepareHeader mr=%u\n", mr);
        free(pcm);
        return 1;
    }

    mr = waveOutWrite(hwo, &hdr, sizeof hdr);
    if (mr != MMSYSERR_NOERROR) {
        printf("FAIL: waveOutWrite mr=%u\n", mr);
        free(pcm);
        return 1;
    }

    Sleep(300);

    MMTIME mmt;
    memset(&mmt, 0, sizeof mmt);
    mmt.wType = TIME_SAMPLES;
    waveOutGetPosition(hwo, &mmt, sizeof mmt);
    printf("WinMM waveOutGetPosition: type=%u samples=%lu\n", mmt.wType,
           (unsigned long)mmt.u.sample);

    waveOutReset(hwo);
    waveOutUnprepareHeader(hwo, &hdr, sizeof hdr);
    waveOutClose(hwo);
    free(pcm);

    if (mmt.u.sample == 0) {
        printf("FAIL: WinMM position stayed 0\n");
        return 1;
    }

    return 0;
}

int main(void)
{
    if (test_wasapi() != 0) {
        return 1;
    }

    if (test_winmm() != 0) {
        return 1;
    }

    printf("audiotest: PASS\n");
    return 0;
}
