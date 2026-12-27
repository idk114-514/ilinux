/*
 * mod_audio.c - Native Darwin/iOS AudioToolbox (AudioQueue) OSS audio driver.
 *
 * Exposes virtual Linux OSS character devices:
 *   - /dev/dsp   (and /dev/audio): PCM playback stream via AudioQueueNewOutput
 *   - /dev/mixer:                  hardware volume control (0..100% L/R)
 *
 * Pure C using dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox")
 * and (on iOS) objc_msgSend on AVAudioSession so there are zero link-time framework
 * requirements on macOS or iOS.  Works with:
 *   - mpv --ao=oss
 *   - SDL_AUDIODRIVER=dsp / OpenAL (drivers=oss) / ffmpeg -f oss
 *   - PulseAudio (module-oss device=/dev/dsp)
 */
#ifdef ILX_MOD_AUDIO

#include "ilx.h"
#include "hostcall.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

/* ---- AudioToolbox C ABI (matching <AudioToolbox/AudioQueue.h>) ---- */
typedef int32_t  ilx_osstatus_t;
typedef void    *ilx_aq_ref;

typedef struct {
    double   mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
} ilx_asbd_t;

typedef struct {
    uint32_t mAudioDataBytesCapacity;
    void    *mAudioData;
    uint32_t mAudioDataByteSize;
    void    *mUserData;
    uint32_t mPacketDescriptionCapacity;
    void    *mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
} ilx_aq_buf_t;

typedef void (*ilx_aq_cb_fn)(void *user_data, ilx_aq_ref aq, ilx_aq_buf_t *buf);

typedef ilx_osstatus_t (*fn_aq_new_output)(const ilx_asbd_t *fmt, ilx_aq_cb_fn cb,
                                           void *user_data, void *run_loop, void *run_loop_mode,
                                           uint32_t flags, ilx_aq_ref *out_aq);
typedef ilx_osstatus_t (*fn_aq_alloc_buf)(ilx_aq_ref aq, uint32_t cap, ilx_aq_buf_t **out_buf);
typedef ilx_osstatus_t (*fn_aq_enqueue)(ilx_aq_ref aq, ilx_aq_buf_t *buf, uint32_t npkt, const void *pkts);
typedef ilx_osstatus_t (*fn_aq_start)(ilx_aq_ref aq, const void *start_time);
typedef ilx_osstatus_t (*fn_aq_stop)(ilx_aq_ref aq, uint8_t immediate);
typedef ilx_osstatus_t (*fn_aq_flush)(ilx_aq_ref aq);
typedef ilx_osstatus_t (*fn_aq_reset)(ilx_aq_ref aq);
typedef ilx_osstatus_t (*fn_aq_dispose)(ilx_aq_ref aq, uint8_t immediate);
typedef ilx_osstatus_t (*fn_aq_set_param)(ilx_aq_ref aq, uint32_t param_id, float value);

#define ILX_KAF_LPCM            0x6c70636dU /* 'lpcm' */
#define ILX_LPCM_FLOAT          (1U << 0)
#define ILX_LPCM_BIG_ENDIAN     (1U << 1)
#define ILX_LPCM_SIGNED_INT     (1U << 2)
#define ILX_LPCM_PACKED         (1U << 3)
#define ILX_AQ_PARAM_VOLUME     1U

/* ---- Linux OSS ioctl constants (<linux/soundcard.h>) ---- */
#define LX_AFMT_U8              0x00000008
#define LX_AFMT_S16_LE          0x00000010
#define LX_AFMT_S16_BE          0x00000020
#define LX_AFMT_S32_LE          0x00001000
#define LX_AFMT_FLOAT           0x00004000

#define LX_SNDCTL_DSP_RESET     0x00005000UL
#define LX_SNDCTL_DSP_SYNC      0x00005001UL
#define LX_SNDCTL_DSP_SPEED     0xc0045002UL
#define LX_SNDCTL_DSP_STEREO    0xc0045003UL
#define LX_SNDCTL_DSP_GETBLKSIZE 0xc0045004UL
#define LX_SNDCTL_DSP_SETFMT    0xc0045005UL
#define LX_SNDCTL_DSP_CHANNELS  0xc0045006UL
#define LX_SNDCTL_DSP_POST      0x00005008UL
#define LX_SNDCTL_DSP_SETFRAGMENT 0xc004500aUL
#define LX_SNDCTL_DSP_GETFMTS   0x8004500bUL
#define LX_SNDCTL_DSP_GETOSPACE 0x8010500cUL
#define LX_SNDCTL_DSP_GETCAPS   0x8004500fUL
#define LX_SNDCTL_DSP_NONBLOCK  0x0000500eUL
#define LX_SNDCTL_DSP_GETODELAY 0x80045017UL
#define LX_OSS_GETVERSION       0x80044d76UL

#define LX_SOUND_MIXER_READ_VOLUME      0x80044d00UL
#define LX_SOUND_MIXER_READ_PCM         0x80044d04UL
#define LX_SOUND_MIXER_READ_DEVMASK     0x80044dfeUL
#define LX_SOUND_MIXER_READ_STEREODEVS  0x80044dfbUL
#define LX_SOUND_MIXER_READ_RECMASK     0x80044dfdUL
#define LX_SOUND_MIXER_READ_CAPS        0x80044dfcUL
#define LX_SOUND_MIXER_WRITE_VOLUME     0xc0044d00UL
#define LX_SOUND_MIXER_WRITE_PCM        0xc0044d04UL

typedef struct {
    int32_t fragments;
    int32_t fragstotal;
    int32_t fragsize;
    int32_t bytes;
} lx_audio_buf_info;

static int              g_at_state; /* 0=uninit, 1=ready, -1=unavail */
static fn_aq_new_output p_aq_new_output;
static fn_aq_alloc_buf  p_aq_alloc_buf;
static fn_aq_enqueue    p_aq_enqueue;
static fn_aq_start      p_aq_start;
static fn_aq_stop       p_aq_stop;
static fn_aq_flush      p_aq_flush;
static fn_aq_reset      p_aq_reset;
static fn_aq_dispose    p_aq_dispose;
static fn_aq_set_param  p_aq_set_param;

static int g_mixer_vol = (85 << 8) | 85; /* L=85%, R=85% */

#ifdef ILX_IOS
static void audio_activate_ios_session(void)
{
    static int done;
    if (done) return;
    done = 1;
    void *h_objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY);
    void *h_avf  = dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY);
    if (!h_objc || !h_avf) return;
    typedef void *(*fn_get_cls)(const char *);
    typedef void *(*fn_sel)(const char *);
    fn_get_cls get_cls = (fn_get_cls)dlsym(h_objc, "objc_getClass");
    fn_sel     reg_sel = (fn_sel)dlsym(h_objc, "sel_registerName");
    void      *ms      = dlsym(h_objc, "objc_msgSend");
    if (!get_cls || !reg_sel || !ms) return;
    void *cls_sess = get_cls("AVAudioSession");
    void *cls_str  = get_cls("NSString");
    if (!cls_sess || !cls_str) return;
    void *sess = ((void *(*)(void *, void *))ms)(cls_sess, reg_sel("sharedInstance"));
    if (!sess) return;
    void *cat = ((void *(*)(void *, void *, const char *))ms)(
        cls_str, reg_sel("stringWithUTF8String:"), "AVAudioSessionCategoryPlayback");
    void *err = NULL;
    if (cat) {
        /* AVAudioSessionCategoryOptionMixWithOthers = 1 */
        ((unsigned char (*)(void *, void *, void *, unsigned long, void **))ms)(
            sess, reg_sel("setCategory:withOptions:error:"), cat, 1UL, &err);
    }
    err = NULL;
    ((unsigned char (*)(void *, void *, unsigned char, void **))ms)(
        sess, reg_sel("setActive:error:"), 1, &err);
}
#endif

static int audio_ensure_loaded(void)
{
    if (g_at_state) return g_at_state > 0 ? 0 : -1;
    void *h = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY);
    if (!h) { g_at_state = -1; return -1; }
    p_aq_new_output = (fn_aq_new_output)dlsym(h, "AudioQueueNewOutput");
    p_aq_alloc_buf  = (fn_aq_alloc_buf)dlsym(h, "AudioQueueAllocateBuffer");
    p_aq_enqueue    = (fn_aq_enqueue)dlsym(h, "AudioQueueEnqueueBuffer");
    p_aq_start      = (fn_aq_start)dlsym(h, "AudioQueueStart");
    p_aq_stop       = (fn_aq_stop)dlsym(h, "AudioQueueStop");
    p_aq_flush      = (fn_aq_flush)dlsym(h, "AudioQueueFlush");
    p_aq_reset      = (fn_aq_reset)dlsym(h, "AudioQueueReset");
    p_aq_dispose    = (fn_aq_dispose)dlsym(h, "AudioQueueDispose");
    p_aq_set_param  = (fn_aq_set_param)dlsym(h, "AudioQueueSetParameter");
    if (!p_aq_new_output || !p_aq_alloc_buf || !p_aq_enqueue ||
        !p_aq_start || !p_aq_stop || !p_aq_dispose) {
        g_at_state = -1;
        return -1;
    }
#ifdef ILX_IOS
    audio_activate_ios_session();
#endif
    g_at_state = 1;
    return 0;
}

#define ILX_AUDIO_MAX_SLOTS 16
#define ILX_AUDIO_NBUFS     6

typedef struct {
    int             used;
    int             fd;        /* backing /dev/null fd owned by guest */
    int             is_mixer;
    int             rate;
    int             channels;
    int             fmt;       /* LX_AFMT_* */
    uint32_t        frag_bytes;
    int             nonblock;
    ilx_aq_ref      aq;
    ilx_aq_buf_t   *bufs[ILX_AUDIO_NBUFS];
    int             free_mask; /* bit i=1 if bufs[i] is available to fill */
    int             inflight;
    uint32_t        queued_bytes;
    int             started;
    pthread_mutex_t lock;
    pthread_cond_t  cv;
} ilx_audio_slot_t;

static ilx_audio_slot_t g_audio[ILX_AUDIO_MAX_SLOTS];
static pthread_mutex_t  g_audio_tbl_lock = PTHREAD_MUTEX_INITIALIZER;

static float mixer_vol_scalar(void)
{
    int l = g_mixer_vol & 0xff;
    int r = (g_mixer_vol >> 8) & 0xff;
    int avg = (l + r) / 2;
    if (avg < 0) avg = 0;
    if (avg > 100) avg = 100;
    return (float)avg / 100.0f;
}

static void audio_aq_cb(void *user_data, ilx_aq_ref aq, ilx_aq_buf_t *buf)
{
    (void)aq;
    ilx_audio_slot_t *s = (ilx_audio_slot_t *)user_data;
    if (!s || !buf) return;
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < ILX_AUDIO_NBUFS; i++) {
        if (s->bufs[i] == buf) {
            s->free_mask |= (1 << i);
            if (s->inflight > 0) s->inflight--;
            if (s->queued_bytes >= buf->mAudioDataByteSize)
                s->queued_bytes -= buf->mAudioDataByteSize;
            else
                s->queued_bytes = 0;
            break;
        }
    }
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->lock);
}

static void audio_teardown_queue_locked(ilx_audio_slot_t *s, int immediate)
{
    ilx_aq_ref aq = s->aq;
    if (!aq) return;
    s->aq = NULL;
    s->started = 0;
    s->inflight = 0;
    s->queued_bytes = 0;
    s->free_mask = 0;
    for (int i = 0; i < ILX_AUDIO_NBUFS; i++) s->bufs[i] = NULL;
    pthread_mutex_unlock(&s->lock);
    if (p_aq_stop)    p_aq_stop(aq, (uint8_t)(immediate ? 1 : 0));
    if (p_aq_dispose) p_aq_dispose(aq, (uint8_t)(immediate ? 1 : 0));
    pthread_mutex_lock(&s->lock);
}

static int audio_ensure_queue_locked(ilx_audio_slot_t *s)
{
    if (s->aq) return 0;
    if (audio_ensure_loaded() != 0) return -1;

    uint32_t bits = 16;
    uint32_t flags = ILX_LPCM_SIGNED_INT | ILX_LPCM_PACKED;
    switch (s->fmt) {
    case LX_AFMT_U8:     bits = 8;  flags = ILX_LPCM_PACKED; break;
    case LX_AFMT_S16_BE: bits = 16; flags = ILX_LPCM_SIGNED_INT | ILX_LPCM_PACKED | ILX_LPCM_BIG_ENDIAN; break;
    case LX_AFMT_S32_LE: bits = 32; flags = ILX_LPCM_SIGNED_INT | ILX_LPCM_PACKED; break;
    case LX_AFMT_FLOAT:  bits = 32; flags = ILX_LPCM_FLOAT | ILX_LPCM_PACKED; break;
    case LX_AFMT_S16_LE:
    default:             bits = 16; flags = ILX_LPCM_SIGNED_INT | ILX_LPCM_PACKED; break;
    }
    uint32_t ch = (uint32_t)(s->channels < 1 ? 1 : (s->channels > 2 ? 2 : s->channels));
    uint32_t bpf = (bits / 8) * ch;
    ilx_asbd_t asbd;
    memset(&asbd, 0, sizeof asbd);
    asbd.mSampleRate       = (double)(s->rate < 8000 ? 44100 : s->rate);
    asbd.mFormatID         = ILX_KAF_LPCM;
    asbd.mFormatFlags      = flags;
    asbd.mBytesPerPacket   = bpf;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerFrame    = bpf;
    asbd.mChannelsPerFrame = ch;
    asbd.mBitsPerChannel   = bits;

    ilx_aq_ref aq = NULL;
    if (p_aq_new_output(&asbd, audio_aq_cb, s, NULL, NULL, 0, &aq) != 0 || !aq)
        return -1;

    uint32_t cap = s->frag_bytes;
    if (cap < 2048) cap = 4096;
    if (cap > 65536) cap = 65536;
    cap = (cap / bpf) * bpf;
    if (cap < bpf) cap = bpf * 512;

    int mask = 0;
    for (int i = 0; i < ILX_AUDIO_NBUFS; i++) {
        ilx_aq_buf_t *b = NULL;
        if (p_aq_alloc_buf(aq, cap, &b) != 0 || !b) {
            p_aq_dispose(aq, 1);
            return -1;
        }
        s->bufs[i] = b;
        mask |= (1 << i);
    }
    if (p_aq_set_param)
        p_aq_set_param(aq, ILX_AQ_PARAM_VOLUME, mixer_vol_scalar());

    s->aq = aq;
    s->frag_bytes = cap;
    s->free_mask = mask;
    s->inflight = 0;
    s->queued_bytes = 0;
    s->started = 0;
    return 0;
}

static ilx_audio_slot_t *audio_find(int fd)
{
    if (fd < 0) return NULL;
    for (int i = 0; i < ILX_AUDIO_MAX_SLOTS; i++)
        if (g_audio[i].used && g_audio[i].fd == fd)
            return &g_audio[i];
    return NULL;
}

int ilx_audio_match_path(const char *guest)
{
    if (!guest) return 0;
    if (strcmp(guest, "/dev/dsp") == 0 || strcmp(guest, "/dev/dsp0") == 0 ||
        strcmp(guest, "/dev/audio") == 0)
        return 1; /* PCM playback */
    if (strcmp(guest, "/dev/mixer") == 0 || strcmp(guest, "/dev/mixer0") == 0)
        return 2; /* Mixer */
    return 0;
}

int ilx_audio_is(int fd)
{
    return audio_find(fd) != NULL;
}

long ilx_audio_open(const char *guest, int lxflags)
{
    int kind = ilx_audio_match_path(guest);
    if (!kind) return -ILX_ENOENT;

    int fd = open("/dev/null", O_RDWR | ((lxflags & 02000000) ? O_CLOEXEC : 0));
    if (fd < 0) return -(long)errno;

    pthread_mutex_lock(&g_audio_tbl_lock);
    int idx = -1;
    for (int i = 0; i < ILX_AUDIO_MAX_SLOTS; i++)
        if (!g_audio[i].used) { idx = i; break; }
    if (idx < 0) {
        pthread_mutex_unlock(&g_audio_tbl_lock);
        close(fd);
        return -24 /* EMFILE */;
    }
    ilx_audio_slot_t *s = &g_audio[idx];
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->used       = 1;
    s->fd         = fd;
    s->is_mixer   = (kind == 2);
    s->rate       = 44100;
    s->channels   = 2;
    s->fmt        = LX_AFMT_S16_LE;
    s->frag_bytes = 4096;
    s->nonblock   = (lxflags & 04000 /* LX_O_NONBLOCK */) != 0;
    pthread_mutex_unlock(&g_audio_tbl_lock);
    return fd;
}

void ilx_audio_closed(int fd)
{
    pthread_mutex_lock(&g_audio_tbl_lock);
    ilx_audio_slot_t *s = audio_find(fd);
    if (!s) {
        pthread_mutex_unlock(&g_audio_tbl_lock);
        return;
    }
    pthread_mutex_lock(&s->lock);
    audio_teardown_queue_locked(s, 0 /* drain */);
    pthread_mutex_unlock(&s->lock);
    pthread_cond_destroy(&s->cv);
    pthread_mutex_destroy(&s->lock);
    s->used = 0;
    s->fd   = -1;
    pthread_mutex_unlock(&g_audio_tbl_lock);
}

void ilx_audio_dup(int oldfd, int newfd)
{
    (void)oldfd; (void)newfd;
    /* Keep the primary slot on oldfd; fork resets the table cleanly. */
}

void ilx_audio_fork_child(void)
{
    pthread_mutex_init(&g_audio_tbl_lock, NULL);
    for (int i = 0; i < ILX_AUDIO_MAX_SLOTS; i++) {
        g_audio[i].used = 0;
        g_audio[i].fd   = -1;
        g_audio[i].aq   = NULL;
    }
}

long ilx_audio_write(int fd, const void *buf, size_t len)
{
    ilx_audio_slot_t *s = audio_find(fd);
    if (!s) return -ILX_EBADF;
    if (s->is_mixer) return -ILX_EINVAL;
    if (!buf && len > 0) return -ILX_EFAULT;
    if (len == 0) return 0;

    pthread_mutex_lock(&s->lock);
    if (audio_ensure_queue_locked(s) != 0) {
        pthread_mutex_unlock(&s->lock);
        return (long)len; /* graceful silent sink if audio device unavailable */
    }

    const uint8_t *src = (const uint8_t *)buf;
    size_t written = 0;
    while (written < len) {
        while (s->free_mask == 0 && s->aq) {
            if (s->nonblock) {
                pthread_mutex_unlock(&s->lock);
                return written > 0 ? (long)written : -35 /* EAGAIN */;
            }
            pthread_cond_wait(&s->cv, &s->lock);
        }
        if (!s->aq) break;
        int bi = -1;
        for (int i = 0; i < ILX_AUDIO_NBUFS; i++)
            if (s->free_mask & (1 << i)) { bi = i; break; }
        if (bi < 0) break;

        ilx_aq_buf_t *ab = s->bufs[bi];
        size_t chunk = len - written;
        if (chunk > ab->mAudioDataBytesCapacity) chunk = ab->mAudioDataBytesCapacity;
        memcpy(ab->mAudioData, src + written, chunk);
        ab->mAudioDataByteSize = (uint32_t)chunk;
        s->free_mask &= ~(1 << bi);
        s->inflight++;
        s->queued_bytes += (uint32_t)chunk;

        ilx_osstatus_t st = p_aq_enqueue(s->aq, ab, 0, NULL);
        if (st != 0) {
            s->free_mask |= (1 << bi);
            if (s->inflight > 0) s->inflight--;
            if (s->queued_bytes >= chunk) s->queued_bytes -= (uint32_t)chunk;
            break;
        }
        if (!s->started && (s->inflight >= 2 || chunk >= ab->mAudioDataBytesCapacity)) {
            if (p_aq_start(s->aq, NULL) == 0) s->started = 1;
        }
        written += chunk;
    }
    if (s->aq && !s->started && s->inflight > 0) {
        if (p_aq_start(s->aq, NULL) == 0) s->started = 1;
    }
    pthread_mutex_unlock(&s->lock);
    return (long)written;
}

long ilx_audio_writev(int fd, const struct iovec *iov, int iovcnt)
{
    if (!iov || iovcnt < 0) return -ILX_EINVAL;
    long total = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (!iov[i].iov_len) continue;
        long r = ilx_audio_write(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total > 0 ? total : r;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}

long ilx_audio_ioctl(int fd, uint64_t req, uint64_t arg)
{
    ilx_audio_slot_t *s = audio_find(fd);
    if (!s) return -ILX_EBADF;
    int32_t *ip = (int32_t *)(uintptr_t)arg;

    switch (req) {
    case LX_OSS_GETVERSION:
        if (!ip) return -ILX_EFAULT;
        *ip = 0x030802; /* OSS 3.8.2 */
        return 0;

    case LX_SOUND_MIXER_READ_VOLUME:
    case LX_SOUND_MIXER_READ_PCM:
        if (!ip) return -ILX_EFAULT;
        *ip = g_mixer_vol;
        return 0;

    case LX_SOUND_MIXER_WRITE_VOLUME:
    case LX_SOUND_MIXER_WRITE_PCM: {
        if (!ip) return -ILX_EFAULT;
        int v = *ip;
        int l = v & 0xff; if (l > 100) l = 100;
        int r = (v >> 8) & 0xff; if (r > 100) r = 100;
        g_mixer_vol = (r << 8) | l;
        *ip = g_mixer_vol;
        float sc = mixer_vol_scalar();
        if (p_aq_set_param) {
            pthread_mutex_lock(&g_audio_tbl_lock);
            for (int i = 0; i < ILX_AUDIO_MAX_SLOTS; i++) {
                if (g_audio[i].used && g_audio[i].aq)
                    p_aq_set_param(g_audio[i].aq, ILX_AQ_PARAM_VOLUME, sc);
            }
            pthread_mutex_unlock(&g_audio_tbl_lock);
        }
        return 0;
    }

    case LX_SOUND_MIXER_READ_DEVMASK:
    case LX_SOUND_MIXER_READ_STEREODEVS:
        if (!ip) return -ILX_EFAULT;
        *ip = (1 << 0) | (1 << 4); /* SOUND_MASK_VOLUME | SOUND_MASK_PCM */
        return 0;

    case LX_SOUND_MIXER_READ_RECMASK:
    case LX_SOUND_MIXER_READ_CAPS:
        if (!ip) return -ILX_EFAULT;
        *ip = 0;
        return 0;

    case LX_SNDCTL_DSP_RESET:
        pthread_mutex_lock(&s->lock);
        audio_teardown_queue_locked(s, 1);
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_SYNC:
        pthread_mutex_lock(&s->lock);
        if (s->aq && s->started && p_aq_flush) {
            ilx_aq_ref aq = s->aq;
            pthread_mutex_unlock(&s->lock);
            p_aq_flush(aq);
            return 0;
        }
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_POST:
        return 0;

    case LX_SNDCTL_DSP_NONBLOCK:
        s->nonblock = 1;
        return 0;

    case LX_SNDCTL_DSP_SPEED:
        if (!ip) return -ILX_EFAULT;
        pthread_mutex_lock(&s->lock);
        if (*ip > 0) {
            int nr = *ip;
            if (nr < 8000) nr = 8000;
            if (nr > 192000) nr = 192000;
            if (nr != s->rate) {
                audio_teardown_queue_locked(s, 1);
                s->rate = nr;
            }
        }
        *ip = s->rate;
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_STEREO:
        if (!ip) return -ILX_EFAULT;
        pthread_mutex_lock(&s->lock);
        {
            int nch = (*ip != 0) ? 2 : 1;
            if (nch != s->channels) {
                audio_teardown_queue_locked(s, 1);
                s->channels = nch;
            }
            *ip = (s->channels == 2) ? 1 : 0;
        }
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_CHANNELS:
        if (!ip) return -ILX_EFAULT;
        pthread_mutex_lock(&s->lock);
        if (*ip > 0) {
            int nch = *ip > 2 ? 2 : *ip;
            if (nch != s->channels) {
                audio_teardown_queue_locked(s, 1);
                s->channels = nch;
            }
        }
        *ip = s->channels;
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_GETFMTS:
        if (!ip) return -ILX_EFAULT;
        *ip = LX_AFMT_U8 | LX_AFMT_S16_LE | LX_AFMT_S16_BE | LX_AFMT_S32_LE | LX_AFMT_FLOAT;
        return 0;

    case LX_SNDCTL_DSP_SETFMT:
        if (!ip) return -ILX_EFAULT;
        pthread_mutex_lock(&s->lock);
        if (*ip != 0 /* AFMT_QUERY */) {
            int nf = *ip;
            if (nf != LX_AFMT_U8 && nf != LX_AFMT_S16_LE && nf != LX_AFMT_S16_BE &&
                nf != LX_AFMT_S32_LE && nf != LX_AFMT_FLOAT)
                nf = LX_AFMT_S16_LE;
            if (nf != s->fmt) {
                audio_teardown_queue_locked(s, 1);
                s->fmt = nf;
            }
        }
        *ip = s->fmt;
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_SETFRAGMENT:
        if (!ip) return -ILX_EFAULT;
        pthread_mutex_lock(&s->lock);
        {
            int shift = (*ip) & 0xffff;
            if (shift < 9) shift = 9;
            if (shift > 16) shift = 16;
            s->frag_bytes = 1U << shift;
        }
        pthread_mutex_unlock(&s->lock);
        return 0;

    case LX_SNDCTL_DSP_GETBLKSIZE:
        if (!ip) return -ILX_EFAULT;
        *ip = (int32_t)s->frag_bytes;
        return 0;

    case LX_SNDCTL_DSP_GETCAPS:
        if (!ip) return -ILX_EFAULT;
        *ip = 0x00001000 /* DSP_CAP_REALTIME */ | 0x00004000 /* DSP_CAP_BATCH */;
        return 0;

    case LX_SNDCTL_DSP_GETOSPACE: {
        if (!arg) return -ILX_EFAULT;
        lx_audio_buf_info *bi = (lx_audio_buf_info *)(uintptr_t)arg;
        pthread_mutex_lock(&s->lock);
        int free_cnt = 0;
        if (s->aq) {
            for (int i = 0; i < ILX_AUDIO_NBUFS; i++)
                if (s->free_mask & (1 << i)) free_cnt++;
        } else {
            free_cnt = ILX_AUDIO_NBUFS;
        }
        bi->fragments  = free_cnt;
        bi->fragstotal = ILX_AUDIO_NBUFS;
        bi->fragsize   = (int32_t)s->frag_bytes;
        bi->bytes      = free_cnt * (int32_t)s->frag_bytes;
        pthread_mutex_unlock(&s->lock);
        return 0;
    }

    case LX_SNDCTL_DSP_GETODELAY:
        if (!ip) return -ILX_EFAULT;
        pthread_mutex_lock(&s->lock);
        *ip = (int32_t)s->queued_bytes;
        pthread_mutex_unlock(&s->lock);
        return 0;

    default:
        return -ILX_EINVAL;
    }
}

static int64_t hc_audio_dispatch(uint64_t op, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a0; (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (op == 0 /* INFO */) return audio_ensure_loaded() == 0 ? 1 : 0;
    return -ILX_ENOSYS;
}

void ilx_mod_audio_init(void)
{
    ilx_hostcall_register(ILX_HC_MOD_AUDIO, "audio", hc_audio_dispatch);
}

#endif /* ILX_MOD_AUDIO */
