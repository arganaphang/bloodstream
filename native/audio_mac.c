// CoreAudio duplex host. Blood owns all signal processing; this file owns devices, threads and
// the buffers that cross between the UI thread and the audio thread.
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHUNK 256
#define TEL_LEN 16
#define RING_LEN 32768u
#define MAX_DEV 64

typedef uint64_t (*process_fn)(float *mem, size_t mem_n, const float *ctl, size_t ctl_n,
                               const float *in, size_t in_n, float *l, size_t l_n,
                               float *r, size_t r_n, float *tel, size_t tel_n, float sr);

typedef struct { AudioDeviceID id; char name[128]; uint32_t in_ch, out_ch; } Dev;

static Dev g_dev[MAX_DEV];
static uint32_t g_dev_n;

static process_fn g_cb;
static float *g_mem; static size_t g_mem_n;

// Triple buffer: the UI writes `back`, swaps it into `mid`; audio swaps `mid` for `front`.
static float *g_ctl[3]; static size_t g_ctl_n;
static uint32_t g_back = 0, g_front = 2;
static _Atomic uint32_t g_mid = 1; // bit 2 marks unread data
#define FRESH 4u

static _Atomic uint32_t g_tel[TEL_LEN];
static _Atomic uint32_t g_tel_load;
static _Atomic uint64_t g_xruns, g_calls;
static float g_tel_local[TEL_LEN];

static float g_ring[RING_LEN];
static _Atomic uint64_t g_ring_w;

static AudioDeviceID g_run_dev, g_agg;
static AudioDeviceIOProcID g_proc;
static uint32_t g_out_off;
static _Atomic uint32_t g_in_ch;
static float g_sr;
static uint32_t g_frames, g_latency;
static double g_ns_per_tick;

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

static AudioObjectPropertyAddress addr(AudioObjectPropertySelector s, AudioObjectPropertyScope c) {
    return (AudioObjectPropertyAddress){ s, c, kAudioObjectPropertyElementMain };
}

static uint32_t channels(AudioDeviceID d, AudioObjectPropertyScope scope) {
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyStreamConfiguration, scope);
    UInt32 sz = 0;
    if (AudioObjectGetPropertyDataSize(d, &a, 0, NULL, &sz) || sz == 0) return 0;
    AudioBufferList *bl = malloc(sz);
    uint32_t n = 0;
    if (!AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, bl))
        for (UInt32 i = 0; i < bl->mNumberBuffers; i++) n += bl->mBuffers[i].mNumberChannels;
    free(bl);
    return n;
}

static uint32_t get_u32(AudioObjectID d, AudioObjectPropertySelector s, AudioObjectPropertyScope c) {
    AudioObjectPropertyAddress a = addr(s, c);
    UInt32 v = 0, sz = sizeof v;
    return AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &v) ? 0 : v;
}

uint64_t bs_devices(void) {
    AudioObjectPropertyAddress a = addr(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    AudioDeviceID ids[MAX_DEV]; UInt32 sz = sizeof ids;
    g_dev_n = 0;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &a, 0, NULL, &sz, ids)) return 0;
    for (UInt32 i = 0; i < sz / sizeof ids[0]; i++) {
        if (ids[i] == g_agg && g_agg) continue;
        Dev *d = &g_dev[g_dev_n];
        d->id = ids[i];
        d->in_ch = channels(ids[i], kAudioDevicePropertyScopeInput);
        d->out_ch = channels(ids[i], kAudioDevicePropertyScopeOutput);
        if (!d->in_ch && !d->out_ch) continue;
        AudioObjectPropertyAddress na = addr(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal);
        CFStringRef s = NULL; UInt32 ssz = sizeof s;
        d->name[0] = 0;
        if (!AudioObjectGetPropertyData(ids[i], &na, 0, NULL, &ssz, &s) && s) {
            CFStringGetCString(s, d->name, sizeof d->name, kCFStringEncodingUTF8);
            CFRelease(s);
        }
        g_dev_n++;
    }
    return g_dev_n;
}

uint64_t bs_device_name(uint64_t i, uint8_t *out, size_t n) {
    if (i >= g_dev_n) return 0;
    size_t len = strlen(g_dev[i].name);
    if (len > n) len = n;
    memcpy(out, g_dev[i].name, len);
    return len;
}
uint64_t bs_device_inputs(uint64_t i) { return i < g_dev_n ? g_dev[i].in_ch : 0; }
uint64_t bs_device_outputs(uint64_t i) { return i < g_dev_n ? g_dev[i].out_ch : 0; }

static uint64_t default_dev(AudioObjectPropertySelector s) {
    uint32_t id = get_u32(kAudioObjectSystemObject, s, kAudioObjectPropertyScopeGlobal);
    for (uint32_t i = 0; i < g_dev_n; i++) if (g_dev[i].id == id) return i;
    return UINT64_MAX;
}
uint64_t bs_default_input(void) { return default_dev(kAudioHardwarePropertyDefaultInputDevice); }
uint64_t bs_default_output(void) { return default_dev(kAudioHardwarePropertyDefaultOutputDevice); }

uint64_t bs_reset(void);

static int ensure(size_t mem_n, size_t ctl_n) {
    if (g_mem && g_mem_n == mem_n && g_ctl_n == ctl_n) return 1;
    if (g_mem) return 0;
    g_mem = calloc(mem_n, sizeof(float));
    for (int i = 0; i < 3; i++) g_ctl[i] = calloc(ctl_n, sizeof(float));
    if (!g_mem || !g_ctl[0] || !g_ctl[1] || !g_ctl[2]) return 0;
    // Touch every page now so the audio thread never takes a zero-fill fault.
    for (size_t i = 0; i < mem_n; i += 1024) ((volatile float *)g_mem)[i] = 0.f;
    g_mem_n = mem_n; g_ctl_n = ctl_n;
    mach_timebase_info_data_t tb; mach_timebase_info(&tb);
    g_ns_per_tick = (double)tb.numer / tb.denom;
    return 1;
}

uint64_t bs_init(process_fn cb, uint64_t mem_n, uint64_t ctl_n) {
    g_cb = cb;
    return ensure(mem_n, ctl_n) ? 1 : 0;
}

uint64_t bs_publish(const float *ctl, size_t n) {
    if (!g_mem || n != g_ctl_n) return 0;
    memcpy(g_ctl[g_back], ctl, n * sizeof(float));
    g_back = atomic_exchange_explicit(&g_mid, g_back | FRESH, memory_order_acq_rel) & 3u;
    return 1;
}

static const float *latest_ctl(void) {
    if (atomic_load_explicit(&g_mid, memory_order_acquire) & FRESH)
        g_front = atomic_exchange_explicit(&g_mid, g_front, memory_order_acq_rel) & 3u;
    return g_ctl[g_front];
}

static void flush_denormals(void) {
#if defined(__aarch64__)
    uint64_t f; __asm__ volatile("mrs %0, fpcr" : "=r"(f));
    f |= 1ull << 24; __asm__ volatile("msr fpcr, %0" : : "r"(f));
#elif defined(__x86_64__)
    unsigned m; __asm__ volatile("stmxcsr %0" : "=m"(m));
    m |= 0x8040; __asm__ volatile("ldmxcsr %0" : : "m"(m));
#endif
}

static void run_chunk(const float *ctl, const float *in, float *l, float *r, size_t n, float sr) {
    uint64_t w = atomic_load_explicit(&g_ring_w, memory_order_relaxed);
    for (size_t i = 0; i < n; i++) g_ring[(w + i) & (RING_LEN - 1)] = in[i];
    atomic_store_explicit(&g_ring_w, w + n, memory_order_release);
    g_cb(g_mem, g_mem_n, ctl, g_ctl_n, in, n, l, n, r, n, g_tel_local, TEL_LEN, sr);
}

static const float *channel(const AudioBufferList *bl, uint32_t ch, uint32_t *stride, uint32_t *frames) {
    for (UInt32 i = 0; i < bl->mNumberBuffers; i++) {
        const AudioBuffer *b = &bl->mBuffers[i];
        if (ch < b->mNumberChannels && b->mData) {
            *stride = b->mNumberChannels;
            *frames = b->mDataByteSize / (4 * b->mNumberChannels);
            return (const float *)b->mData + ch;
        }
        ch -= ch < b->mNumberChannels ? ch : b->mNumberChannels;
    }
    return NULL;
}

static OSStatus io(AudioObjectID dev, const AudioTimeStamp *now, const AudioBufferList *in_bl,
                   const AudioTimeStamp *it, AudioBufferList *out_bl, const AudioTimeStamp *ot, void *u) {
    (void)dev; (void)now; (void)it; (void)ot; (void)u;
    uint64_t t0 = mach_absolute_time();
    flush_denormals();
    for (UInt32 i = 0; i < out_bl->mNumberBuffers; i++)
        memset(out_bl->mBuffers[i].mData, 0, out_bl->mBuffers[i].mDataByteSize);
    uint32_t is = 1, os = 1, rs = 1, in_n = 0, n = 0, rn = 0;
    const float *in = channel(in_bl, atomic_load_explicit(&g_in_ch, memory_order_relaxed), &is, &in_n);
    float *ol = (float *)channel(out_bl, g_out_off, &os, &n);
    float *or = (float *)channel(out_bl, g_out_off + 1, &rs, &rn);
    if (!ol) return noErr;
    const float *ctl = latest_ctl();
    float bi[CHUNK], bl[CHUNK], br[CHUNK];
    for (uint32_t at = 0; at < n; at += CHUNK) {
        uint32_t k = n - at < CHUNK ? n - at : CHUNK;
        for (uint32_t i = 0; i < k; i++) bi[i] = in && at + i < in_n ? in[(at + i) * is] : 0.f;
        run_chunk(ctl, bi, bl, br, k, g_sr);
        for (uint32_t i = 0; i < k; i++) {
            ol[(at + i) * os] = or ? bl[i] : 0.5f * (bl[i] + br[i]);
            if (or) or[(at + i) * rs] = br[i];
        }
    }
    for (int i = 0; i < TEL_LEN; i++) atomic_store_explicit(&g_tel[i], f2u(g_tel_local[i]), memory_order_relaxed);
    double ns = (double)(mach_absolute_time() - t0) * g_ns_per_tick;
    float load = (float)(ns * 1e-9 * g_sr / n);
    float old = u2f(atomic_load_explicit(&g_tel_load, memory_order_relaxed));
    atomic_store_explicit(&g_tel_load, f2u(load > old ? load : old * 0.99f + load * 0.01f), memory_order_relaxed);
    if (load > 1.f) atomic_fetch_add_explicit(&g_xruns, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_calls, 1, memory_order_relaxed);
    return noErr;
}

static uint32_t side_latency(AudioDeviceID d, AudioObjectPropertyScope c) {
    uint32_t v = get_u32(d, kAudioDevicePropertyLatency, c) + get_u32(d, kAudioDevicePropertySafetyOffset, c);
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyStreams, c);
    AudioStreamID st[16]; UInt32 sz = sizeof st;
    if (!AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, st) && sz >= sizeof st[0])
        v += get_u32(st[0], kAudioStreamPropertyLatency, kAudioObjectPropertyScopeGlobal);
    return v;
}

void bs_stop(void) {
    if (g_proc) {
        AudioDeviceStop(g_run_dev, g_proc);
        AudioDeviceDestroyIOProcID(g_run_dev, g_proc);
        g_proc = NULL;
    }
    if (g_agg) { AudioHardwareDestroyAggregateDevice(g_agg); g_agg = 0; }
    g_run_dev = 0;
}

static CFStringRef uid_of(AudioDeviceID d) {
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal);
    CFStringRef s = NULL; UInt32 sz = sizeof s;
    return AudioObjectGetPropertyData(d, &a, 0, NULL, &sz, &s) ? NULL : s;
}

// Two different devices have separate clocks, so join them in a private aggregate device with
// drift correction on the output side.
static OSStatus make_aggregate(AudioDeviceID in, AudioDeviceID out, AudioDeviceID *agg) {
    CFStringRef ui = uid_of(in), uo = uid_of(out);
    if (!ui || !uo) { if (ui) CFRelease(ui); if (uo) CFRelease(uo); return kAudioHardwareBadDeviceError; }
    int one = 1, zero = 0;
    CFNumberRef n1 = CFNumberCreate(NULL, kCFNumberIntType, &one), n0 = CFNumberCreate(NULL, kCFNumberIntType, &zero);
    CFMutableDictionaryRef sub[2];
    CFStringRef uids[2] = { ui, uo };
    for (int i = 0; i < 2; i++) {
        sub[i] = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        CFDictionarySetValue(sub[i], CFSTR(kAudioSubDeviceUIDKey), uids[i]);
        CFDictionarySetValue(sub[i], CFSTR(kAudioSubDeviceDriftCompensationKey), i ? n1 : n0);
    }
    CFArrayRef list = CFArrayCreate(NULL, (const void **)sub, 2, &kCFTypeArrayCallBacks);
    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    char uid[64]; snprintf(uid, sizeof uid, "bloodstream.duplex.%llu", (unsigned long long)mach_absolute_time());
    CFStringRef cuid = CFStringCreateWithCString(NULL, uid, kCFStringEncodingUTF8);
    CFDictionarySetValue(d, CFSTR(kAudioAggregateDeviceNameKey), CFSTR("Bloodstream Duplex"));
    CFDictionarySetValue(d, CFSTR(kAudioAggregateDeviceUIDKey), cuid);
    CFDictionarySetValue(d, CFSTR(kAudioAggregateDeviceIsPrivateKey), n1);
    CFDictionarySetValue(d, CFSTR(kAudioAggregateDeviceMainSubDeviceKey), ui);
    CFDictionarySetValue(d, CFSTR(kAudioAggregateDeviceSubDeviceListKey), list);
    OSStatus e = AudioHardwareCreateAggregateDevice(d, agg);
    CFRelease(d); CFRelease(cuid); CFRelease(list); CFRelease(sub[0]); CFRelease(sub[1]);
    CFRelease(n1); CFRelease(n0); CFRelease(ui); CFRelease(uo);
    // The aggregate publishes its streams asynchronously.
    for (int i = 0; !e && i < 50 && !channels(*agg, kAudioDevicePropertyScopeOutput); i++) {
        struct timespec ts = { 0, 20000000 }; nanosleep(&ts, NULL);
    }
    return e;
}

static int64_t start(AudioDeviceID in, AudioDeviceID out, uint32_t in_dev_outs, uint64_t frames) {
    bs_stop();
    bs_reset();
    AudioDeviceID dev = in;
    OSStatus e;
    g_out_off = 0;
    if (in != out) {
        if ((e = make_aggregate(in, out, &g_agg))) { g_agg = 0; return e; }
        dev = g_agg;
        g_out_off = in_dev_outs;
    }
    AudioObjectPropertyAddress a = addr(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
    UInt32 want = (UInt32)frames;
    AudioObjectSetPropertyData(dev, &a, 0, NULL, sizeof want, &want);
    g_frames = get_u32(dev, kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal);
    a = addr(kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal);
    Float64 sr = 0; UInt32 sz = sizeof sr;
    if ((e = AudioObjectGetPropertyData(dev, &a, 0, NULL, &sz, &sr)) || sr < 8000) { bs_stop(); return e ? e : -2; }
    g_sr = (float)sr;
    g_latency = side_latency(in, kAudioDevicePropertyScopeInput) + side_latency(out, kAudioDevicePropertyScopeOutput) + 2 * g_frames;
    atomic_store(&g_xruns, 0); atomic_store(&g_calls, 0); atomic_store(&g_tel_load, 0);
    if ((e = AudioDeviceCreateIOProcID(dev, io, NULL, &g_proc))) { g_proc = NULL; bs_stop(); return e; }
    g_run_dev = dev;
    if ((e = AudioDeviceStart(dev, g_proc))) { bs_stop(); return e; }
    return 0;
}

// Starting can block for as long as the microphone prompt is open, so it gets its own thread.
static struct { AudioDeviceID in, out; uint32_t outs; uint64_t frames; } g_req;
static _Atomic int g_state; // 0 idle, 1 starting, 2 finished
static int64_t g_result;
static void *starter(void *u) {
    (void)u;
    g_result = start(g_req.in, g_req.out, g_req.outs, g_req.frames);
    atomic_store_explicit(&g_state, 2, memory_order_release);
    return NULL;
}
uint64_t bs_start(uint64_t in_ix, uint64_t out_ix, uint64_t frames) {
    if (atomic_load(&g_state) != 0 || !g_cb || !g_mem || in_ix >= g_dev_n || out_ix >= g_dev_n) return 0;
    g_req.in = g_dev[in_ix].id; g_req.out = g_dev[out_ix].id;
    g_req.outs = g_dev[in_ix].out_ch; g_req.frames = frames;
    atomic_store(&g_state, 1);
    pthread_t t;
    if (pthread_create(&t, NULL, starter, NULL)) { atomic_store(&g_state, 0); return 0; }
    pthread_detach(t);
    return 1;
}
// 0 idle, 1 still starting, 2 just finished (then `bs_start_error` holds the result).
uint64_t bs_start_poll(void) {
    int s = atomic_load_explicit(&g_state, memory_order_acquire);
    if (s == 2) atomic_store(&g_state, 0);
    return (uint64_t)s;
}
int64_t bs_start_error(void) { return g_result; }

void bs_input_channel(uint64_t ch) { atomic_store_explicit(&g_in_ch, (uint32_t)ch, memory_order_relaxed); }
uint64_t bs_sample_rate(void) { return (uint64_t)g_sr; }
uint64_t bs_buffer_frames(void) { return g_frames; }
uint64_t bs_latency_frames(void) { return g_latency; }
uint64_t bs_xruns(void) { return atomic_load_explicit(&g_xruns, memory_order_relaxed); }
uint64_t bs_calls(void) { return atomic_load_explicit(&g_calls, memory_order_relaxed); }

// Last slot carries the smoothed peak DSP load as a fraction of the buffer period.
uint64_t bs_telemetry(float *out, size_t n) {
    for (size_t i = 0; i < n && i < TEL_LEN; i++) out[i] = u2f(atomic_load_explicit(&g_tel[i], memory_order_relaxed));
    if (n >= TEL_LEN) out[TEL_LEN - 1] = u2f(atomic_load_explicit(&g_tel_load, memory_order_relaxed));
    return n;
}

// Copies the newest dry input samples, oldest first, for the tuner.
uint64_t bs_input_tail(float *out, size_t n) {
    uint64_t w = atomic_load_explicit(&g_ring_w, memory_order_acquire);
    if (n > RING_LEN / 2 || w < n) return 0;
    for (size_t i = 0; i < n; i++) out[i] = g_ring[(w - n + i) & (RING_LEN - 1)];
    return n;
}

// Runs the processor on a separate thread, the way CoreAudio does, over a caller's signal.
typedef struct { const float *in; float *l, *r; size_t n; float sr; } Job;
static void *job(void *p) {
    Job *j = p; flush_denormals();
    for (size_t at = 0; at < j->n; at += 64) {
        size_t k = j->n - at < 64 ? j->n - at : 64;
        run_chunk(latest_ctl(), j->in + at, j->l + at, j->r + at, k, j->sr);
    }
    return NULL;
}
uint64_t bs_offline(const float *in, size_t n, float *l, size_t ln, float *r, size_t rn, float sr) {
    if (!g_cb || !g_mem || ln < n || rn < n || g_proc) return 0;
    Job j = { in, l, r, n, sr }; pthread_t t;
    uint64_t t0 = mach_absolute_time();
    if (pthread_create(&t, NULL, job, &j)) return 0;
    pthread_join(t, NULL);
    return (uint64_t)((double)(mach_absolute_time() - t0) * g_ns_per_tick);
}
uint64_t bs_reset(void) { if (!g_mem || g_proc) return 0; memset(g_mem, 0, g_mem_n * sizeof(float)); memset(g_tel_local, 0, sizeof g_tel_local); return 1; }

// Fills output rows y0..y1 of an `ow`-wide RGBA image from art pixels, `s` output pixels each.
// Art pixels stay flat; only an output pixel that straddles two of them is blended.
typedef struct { uint32_t a, b, t; } Tap;
static Tap tap(uint64_t o, float s, uint64_t n) {
    float lo = (float)o / s, hi = (float)(o + 1) / s;
    uint32_t a = (uint32_t)(lo + 1e-4f), b = (uint32_t)(hi - 1e-4f);
    if (a >= n) a = (uint32_t)n - 1;
    if (b >= n) b = (uint32_t)n - 1;
    return (Tap){ a, b, b > a ? (uint32_t)((hi - (float)b) / (hi - lo) * 256.f) : 0 };
}
static uint32_t blend(uint32_t p, uint32_t q, uint32_t t) {
    uint32_t rb = (((p & 0xFF00FFu) * (256 - t) + (q & 0xFF00FFu) * t) >> 8) & 0xFF00FFu;
    uint32_t g = (((p & 0xFF00u) * (256 - t) + (q & 0xFF00u) * t) >> 8) & 0xFF00u;
    return 0xFF000000u | rb | g;
}
uint64_t bs_scale(const uint32_t *src, size_t n, uint64_t w, float s, uint64_t ow, uint64_t y0, uint64_t y1, uint8_t *dst, size_t dn) {
    if (!w || n < w || !(s > 0.f) || y1 < y0 || dn < (y1 - y0) * ow * 4) return 0;
    Tap *tx = malloc(ow * sizeof *tx);
    if (!tx) return 0;
    for (uint64_t x = 0; x < ow; x++) tx[x] = tap(x, s, w);
    uint32_t *d = (uint32_t *)(void *)dst;
    Tap last = { 0, 0, 0 };
    for (uint64_t y = y0; y < y1; y++, d += ow) {
        Tap ty = tap(y, s, n / w);
        if (y > y0 && !ty.t && !last.t && ty.a == last.a) { memcpy(d, d - ow, ow * 4); continue; }
        const uint32_t *r0 = src + ty.a * w, *r1 = src + ty.b * w;
        for (uint64_t x = 0; x < ow; x++) {
            Tap t = tx[x];
            uint32_t p = t.t ? blend(r0[t.a], r0[t.b], t.t) : r0[t.a];
            if (ty.t) p = blend(p, t.t ? blend(r1[t.a], r1[t.b], t.t) : r1[t.a], ty.t);
            d[x] = p;
        }
        last = ty;
    }
    free(tx);
    return 1;
}
