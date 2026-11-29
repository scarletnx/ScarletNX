/* SPDX-License-Identifier: GPL-3.0-or-later
   Copyright 2026 the ScarletNX contributors */
/* What the service files share: the event helpers, each family's constructors and init, and the includes every
   service file relies on */
#ifndef SNX_SERVICES_INT_H
#define SNX_SERVICES_INT_H
#include "nx/hle/services/services.h"
#include "nx/hle/kernel/ipc.h"
#include "nx/hle/kernel/kernel.h"
#include "nx/hle/services/audren_dsp.h"
#include "nx/memory/mem.h"
#include "nx/runtime/main.h"
#include "nx/runtime/options.h"
#include "nx/runtime/platform/log.h"
#include "nx/runtime/platform/overlay.h" /* the keyboard's box's line, which am's answer holds */
#include "nx/runtime/platform/plat.h"
#include <stdlib.h>
#include <string.h>

/* ---- services.c */
/* The services keep their events and shared memories as kernel object ids (kobj_id), which a save state holds as they
   are: kev and kshm are the objects again, and ev_signal, ev_clear and shm_ptr act on them by id */
/* An id that names no object of the type (0, or one a damaged save state held) gives NULL, and ev_signal and ev_clear
   do nothing with it. The shared memories' ids are checked when a state is loaded */
static inline KEvent* kev(u32 id) {
    KObj* o = kobj_at(id);
    return o && o->type == KO_EVENT ? (KEvent*)o : NULL;
}
static inline KShmem* kshm(u32 id) {
    KObj* o = kobj_at(id);
    return o && o->type == KO_SHMEM ? (KShmem*)o : NULL;
}
static inline void ev_signal(u32 id) {
    KEvent* e = kev(id);
    if (e) kevent_signal(e);
}
static inline void ev_clear(u32 id) {
    KEvent* e = kev(id);
    if (e) kevent_clear(e);
}
static inline u8* shm_ptr(u32 id) { return kshmem_ptr(kshm(id)); }
u32 ev_handle(u32 ev); /* a handle to the event for a reply, with its own reference */
/* a new event for a reply that only the game holds, signaled or not. Returns 0, OutOfHandles with the handle table
   full or OutOfResource with every event in use, for a handler to return */
int new_event(u32* event, const char* name, int signaled);
u32 owned_event(const char* name); /* a new event the service keeps a reference on: its id */

/* ---- sm.c */
SvcObj* new_sm(void);

/* ---- am.c */
extern const u64 g_user_id[2];
void am_init(void); /* the applet events, and the messages queued at startup */
SvcObj* new_appletoe(void);
SvcObj* new_appletae(void);
SvcObj* new_gsv_session(void); /* the TIPC graphics supervisor session that am returns */

/* ---- vi.c: grc's offscreen layers, which am's movie maker opens */
int vi_offscreen_layer_open(u64 layer_id); /* its binder id, 0 when no layer is free */
void vi_offscreen_layer_close(u64 layer_id);
SvcObj* vi_binder_driver_new(void); /* an IHOSBinderDriver: the video proxy the layers are reached through */

/* ---- users.c: the console's users (common/utilities/users.h) */
void snx_users_init(void); /* snx_users_load of the data folder's users/, the game stopped if it says no */

/* ---- set.c */
void set_language_code(int lang, u8 code[8]); /* the 8-byte LanguageCode, en-US for an index out of range */
SvcObj* new_set(void);
SvcObj* new_setsys(void);


/* ---- acc.c */
SvcObj* new_acc(void);
SvcObj* new_acc_system(void); /* acc:u1 */
SvcObj* new_acc_admin(void);  /* acc:su */
/* the uid (NULL: not asked) and the nickname (size 0: not asked) of the user playing, read under acc's lock: acc:su
   moves, deletes and renames users while other services ask */
void acc_playing(u64 uid[2], char* nickname, size_t size);

/* ---- ldr.c: ldr:ro and ro:1 */
SvcObj* new_ldr(void);
SvcObj* new_ro1(void);

/* ---- audio.c */
/* whether [addr, addr + size) is guest memory with perm, block by block */
int snx_audio_guest_ok(u64 addr, u64 size, u32 perm);
void audio_init(void); /* the renderer's event, before the audio clock runs */
void audio_clock(void* arg);
SvcObj* new_aud(void);   /* aud:u, the Ounce native audio manager */

/* ---- misc.c: the small services */
SvcObj* new_apm(void);
SvcObj* new_lm(void);
SvcObj* new_friend(void);
SvcObj* new_chat(void);
SvcObj* new_ntc(void);
SvcObj* new_stpl(void);
SvcObj* new_ns(void);
SvcObj* new_psm(void);
SvcObj* new_fatal(void);
SvcObj* new_csrng(void);
SvcObj* new_mm(void);
SvcObj* new_nfp(void);
SvcObj* new_nfc(void);
SvcObj* new_caps(void);
SvcObj* new_capssu(void);
SvcObj* new_bcat(void);
SvcObj* new_nim(void);
SvcObj* new_aoc(void);
SvcObj* new_irs(void);
SvcObj* new_mii(void);
SvcObj* new_ectx(void);
SvcObj* new_spl(void);
SvcObj* new_btmu(void);
u32 apm_configuration(u32 mode); /* apm's performance configuration of a mode, Normal (0) or Boost */
void apm_set_configuration(u32 mode, u32 config);
void apm_cpu_boost(u32 boost); /* am's SetCpuBoostMode: Boost mode's configuration for it */
SvcObj* new_olsc(void);

/* ---- audren.c: the audio renderer */
/* a renderer of the internal parameters at params, stopped: its name, its slot plus 1, or 0 when it can't be made
   (parameters the DSP refuses, or every slot taken). manual: the game executes it itself */
u32 audren_open(const u8* params, int manual);
void audren_close(u32 id);
struct ARRen* audren_at(u32 id); /* the open renderer id names, NULL for none */
/* an update of renderer id, from the guest's input buffer into its output buffer: 0 or the renderer's result */
int audren_update(u32 id, u64 in, u64 in_size, u64 out, u64 out_size);
void audren_tick(void);                              /* one frame of every started renderer */
void audren_volume(float gain); /* the output device's volume (audio.c), on every renderer's host output */

/* ---- HLE state in g_hle (hle.h): each file's, and the pools of its objects. The data of a service object (the
   types starting with u32 obj) comes from svcobj_new_data, under ipc.c's lock, which guards every such pool */

/* ---- acc.c */
#define SNX_ACC_PICTURE_MAX 0x20000 /* the most of the user's picture a game takes */
/* the profiles and account managers a game holds at once: one or two for each user (eight at most on a console),
   with room for a game that keeps one for each it asked */
#define ACC_USERS 256
/* an IProfile's or IManagerForApplication's: the user it was made for */
typedef struct {
    u32 obj;
    u64 uid[2];
} AccUser;
typedef struct {
    /* the picture of a user with none of its own, drawn at the first ask and kept */
    struct {
        u32 size;
        int made, overflow; /* made: drawn or tried; overflow: more than SNX_ACC_PICTURE_MAX came */
        u8 d[SNX_ACC_PICTURE_MAX];
    } pic;
    AccUser users[ACC_USERS];
    u32 user_next;
    /* StoreOpenContext ran: the open user is kept for the program ExecuteProgram starts next */
    int context_stored;
    /* the id token an account server issued for the title at EnsureIdTokenCacheAsync, which LoadIdTokenCache
       answers: none here, where there is no account server */
    char token[4096];
} HleAcc;
/* acc's host side: the picture's lock (hle.h's g_host) */
typedef struct {
    PMutex pic_lk;
    /* acc's commands read and change the users (g_users) under it: acc:su's registration and editor change them while
       the game's threads read them */
    PMutex users_lk;
    char users_dir[4096]; /* the users/ folder users.ini is in (snx_users_init); empty: nothing is written */
} HostAcc;

/* ---- am.c */
#define AM_MESSAGES     16 /* the application's message queue */
#define AM_USER_CHANNEL 8
#define AM_IN_DATA      8  /* the storages a library applet holds: those the game pushed */
#define AM_OUT_DATA     16 /* and its interactive replies */
#define SWKBD_TEXT_CHARS 0x1fa /* the inline keyboard's calc argument's input text, UTF-16 */
/* the storages a game holds at once: launch parameters, the user channel's AM_USER_CHANNEL, each library applet's
   AM_IN_DATA and AM_OUT_DATA, and those the game keeps between them */
#define AM_STORAGES 512
#define AM_ACCESSORS 256 /* a storage's accessors: one each while the game reads or writes it, usually just opened */
#define AM_VOLUMES   64  /* the audio controllers: one per proxy a game opens, which it does a few times */
#define AM_LOCKS     64  /* the lock accessors: one for each button reader or writer a game asks for */
/* the library applets: one runs at a time, and a game keeps few accessors after (a keyboard inline, one shown) */
#define AM_APPLETS 32
/* IStorage's data: its bytes in d, or a transfer memory's guest pages */
typedef struct {
    u32 obj;
    int handle_only; /* CreateHandleStorage's: only OpenTransferStorage opens it */
    u64 size;
    u64 guest; /* where the transfer memory's pages are, 0 for bytes kept here */
    u32 tmem;  /* the transfer memory's id */
    u8* d; /* size bytes (one at least), the storage's own allocation, freed with it */
} StorageData;
/* IStorageAccessor's and ITransferStorageAccessor's: the storage they hold a reference on */
typedef struct {
    u32 obj;
    SvcObj* storage;
} AmAccessor;
/* IAudioController's volumes, from 0 to 1: what the game expects itself and a library applet to play at */
typedef struct {
    u32 obj;
    float main_volume, library_volume;
} AmVolumes;
/* ILockAccessor's */
typedef struct {
    u32 obj;
    int locked;
    u32 event;
} AmLock;
/* ILibraryAppletAccessor's */
typedef struct {
    u32 obj;
    u32 applet_id, mode;
    u32 state_ev, out_ev, interactive_ev, unknown170_ev; /* unknown170_ev: never signaled (am.swipc) */
    SvcObj* in[AM_IN_DATA]; /* the storages the game pushed, in order (common arguments first) */
    int nin;
    SvcObj* out[AM_OUT_DATA]; /* the interactive replies, oldest first */
    int nout;
    int out_popped;
    int completed;
    /* the inline keyboard's state, its text (UTF-16) and the reply encoding the game asked for */
    u32 kb_state, kb_max;
    i32 kb_cursor;
    int kb_utf8;
    u32 kb_len;
    u16 kb_text[SWKBD_TEXT_CHARS];
} LibApplet;
typedef struct {
    /* the application's message queue: a message stays queued until ReceiveMessage takes it, and the event is
       signaled while one is */
    u32 msg_event;
    u32 sleep_lock_event; /* the sleep lock is granted at once, so this is signaled from the first request on */
    u32 launchable_event; /* library applets can be launched from the start */
    u32 resolution_event; /* signaled when docked's Auto changes the display resolution while the game runs */
    SvcObj* user_channel[AM_USER_CHANNEL]; /* copies of the storages unpopped, the last one on top */
    u32 user_count;
    /* the application's programs (ExecuteProgram): this one's index, the one that started it (its index plus 1, 0 when
       the system did) and the one to start once this one ends (its index plus 1, 0 for none) */
    int program, started_by, execute;
    u8 vr_mode; /* as the game turned it: the screen is not split for it */
    u32 msgs[AM_MESSAGES];
    u32 head, count;
    int preselected_popped; /* the preselected user launch parameter is given once */
    u64 next_layer;         /* CreateManagedDisplayLayer's ids, from 1, and the movie makers' layers' */
    u64 movie_layer;        /* the offscreen layer of the movie maker CreateMovieMaker made last */
    u32 idle_extension;     /* ISelfController's two settings a game reads back, as it made them */
    u8 auto_sleep_disabled;
    u8 vr_mode_3d;          /* on between BeginVrMode3d and EndVrMode3d */
    u8* nacp;               /* the game's control.nacp in its data folder, read on first use; NULL with none */
    u64 nacp_size;
    int nacp_read;
    /* the normal and journal sizes ExtendSaveData gave the account's (0) and the device's (1) save, which
       GetSaveDataSize answers from then on, for the rest of the run */
    i64 save_size[2][2];
    int save_extended[2];
    /* the objects' data */
    StorageData storages[AM_STORAGES];
    AmAccessor accessors[AM_ACCESSORS];
    AmVolumes volumes[AM_VOLUMES];
    AmLock lock_objs[AM_LOCKS];
    LibApplet applets[AM_APPLETS];
    u32 storage_next, accessor_next, volume_next, lock_obj_next, applet_next;
} HleAm;
/* am's host side: locks and condition variables, which a save state never holds (hle.h's g_host). And under lock, the
   software keyboard's box over the game (am.c), the host's too: the ticket of the box shown last (0 none), whether it
   waits for its answer and who for, the inline keyboard of an applet (its slot + 1 and object) or, kb_inline 0, the
   thread of a whole applet, waiting on kb_cv; and that thread's answer, the ticket answered with its text or a cancel */
typedef struct {
    PMutex lock;
    PCond kb_cv;
    u32 kb_ticket;
    int kb_open;
    u32 kb_inline, kb_obj;
    u32 kb_answered;
    int kb_cancelled;
    char kb_text[OVERLAY_KB_TEXT];
    /* the controller applet's dialog, the same way: the ticket of the dialog shown last (0 none), whether a thread
       waits for it on ctrl_cv, and the ticket answered with whether it was cancelled */
    PCond ctrl_cv;
    u32 ctrl_ticket;
    int ctrl_open;
    u32 ctrl_answered;
    int ctrl_cancelled;
} HostAm;

/* ---- audio_host.c */
/* what a host output still held, in samples, past what the console would still be playing, each time sound came for
   it while it played (a renderer's frame, an audio out's buffer). Since the log's last line about it: the turns of
   sound that came and their samples, the samples held at their least and most and summed, the turns that found none
   held, those dropped at the bound, and those played shorter to bring it to the target with the samples they left
   out. For the target: the samples so far of the window that is open and the least held in it, the samples since a
   turn found none held, the samples over the target the last whole window held, and the part of a sample to leave out
   that the turns so far owe, in 65536ths */
typedef struct {
    u32 frames, samples, least, most, empty, dropped, shortened, cut;
    u64 sum;
    u32 window, floor, calm, over, owed;
} AudioHostQueue;
/* the words of an output's line in the log: what a turn of sound is called, what the sound held is counted past
   (empty when it is all the host holds), and what a turn that found none held found */
typedef struct {
    const char *unit, *past, *none;
} AudioHostWords;
/* n samples at rate come for an output whose host holds queued samples past what the console would still play: -1
   when they are dropped, not given to the host, else how many of them to leave out, playing them shorter
   (snx_audio_host_shorten). Once in 10 s of sound, the log's line about q, with words, in line (else empty) */
int snx_audio_host_frame(AudioHostQueue* q, u32 rate, u32 n, u32 queued, const AudioHostWords* words, char* line,
                         size_t size);
void snx_audio_host_shorten(const u8* in, u32 n, u32 channels, u32 m, u32 from, u32 count, u8* out);
#define SNX_AUDIO_HOST_LINE 320 /* the bytes a line takes */

/* ---- audio.c */
#define SNX_AUDREN_METHODS 18 /* nn/audio_renderer.c's M_COUNT */
#define AUDOUT_BUFFERS 64 /* appended and released buffers an audio out holds */
#define AUDOUT_MAX     32 /* the audio outs open at once: the console's audout:u has a dozen (Eden's 12 sessions) */
/* the firmware keeps 24 decoders (OutOfOpusDecoders after), as many as the pool holds: audio.c counts the slots
   taken, a closing decoder's among them, before an open takes one */
#define SNX_HWOPUS_MAX_DECODERS 24
#define HWOPUS_POOL             SNX_HWOPUS_MAX_DECODERS
struct AVCodecContext;
struct AVPacket;
struct AVFrame;
/* an audio out (nn/audio.c): its buffers in one ring, the released ones first, oldest to newest, then the ones still
   queued */
typedef struct AudOut {
    u64 guest; /* the game's nn::audio::AudioOut, which names the out: 0 for a free slot */
    u32 channels, started;
    float volume;
    PAudio* output;          /* NULL without a host device: the buffers are still played on the clock */
    u32 ev;                  /* the buffer event (a buffer released), 0 until the game registers one */
    u64 tag[AUDOUT_BUFFERS]; /* each buffer's nn::audio::AudioOutBuffer */
    u32 frames[AUDOUT_BUFFERS];
    u32 first, nreleased, nqueued;
    u32 head_played; /* frames of the first queued buffer already played */
    u64 t0;          /* the guest time (guest_ns) the clock started counting the queued buffers at */
    u64 t0_frames;   /* frames played since t0 */
    u64 played;      /* GetAudioOutPlayedSampleCount */
} AudOut;
/* a hardware Opus decoder (audio.c): one of the pool is a game's (nn/codec.c), named by its decoder object */
typedef struct {
    u64 guest; /* the game's decoder object, which names the decoder: 0 for a free slot */
    u32 rate, channels, step;
    /* how it was opened, for a save state's load to open it again: the streams and their channels' places, mapped
       set for a multistream decoder */
    u32 streams, stereo_streams, mapped;
    u8 mapping[255];
    PMutex lk;
#ifndef SNX_NO_H264
    struct AVCodecContext* dec;
    struct AVPacket* pkt;
    struct AVFrame* frame;
#endif
    i16* queue;  /* channels * cap samples, interleaved, at the decoder's rate */
    float* taps; /* the filter's ntaps coefficients (none at 48 kHz) */
    float* hist; /* the last ntaps samples of each channel at 48 kHz, a ring at hpos */
    u32 queued, cap, phase, ntaps, hpos;
} HwOpus;
/* a decoder of one stream outside the service (audio.c), for nn/codec.c's hwacod: NULL when it can't be opened. A
   packet is the service's, behind its 8 byte header; out takes its samples, interleaved, little-endian */
HwOpus* hwopus_new(u32 rate, u32 channels);
/* the pool's decoders (nn/codec.c): h opened for rate and channels, one stream (mapping NULL) or streams of them with
   stereo_streams coupled and mapping placing their channels, 0 when it can't be; and closed */
int hwopus_open(HwOpus* h, u32 rate, u32 channels, u32 streams, u32 stereo_streams, const u8* mapping);
void hwopus_free(HwOpus* h);
u32 hwopus_packet_samples(const HwOpus* h, const u8* payload, u32 size);
u32 hwopus_work_size(u32 rate, u32 channels, u32 streams, u32 stereo_streams, int multi, u32 flags, int dsp);
void hwopus_delete(HwOpus* h);
int hwopus_decode_packet(HwOpus* h, const u8* in, u64 in_size, i16* out, u64 out_size, int reset, u32* consumed,
                         u32* samples);
/* the Ounce's output streams (nn/audio_stream.c) played up to now, guest time: the audio clock's turn */
void outstream_tick(u64 now);
typedef struct {
    u32 ev;              /* the renderers' system event, every frame */
    float device_volume; /* the output device's, as SetAudioDeviceOutputVolume set it */
    u8 auto_tune;        /* the output volume's auto-tune mode, for its getter: what plays keeps its volume */
    u32 hwopus_live;     /* decoders open, across every hwopus session */
    AudOut outs_pool[AUDOUT_MAX]; /* every open audio out, for the clock */
    HwOpus opus[HWOPUS_POOL];
    u32 out_next, opus_next;
    /* the SDK's managers RequestUpdateAudioRenderer runs (nn/audio_renderer.c), found once: 0 not looked for, 1 every
       one found, 2 some missing */
    u64 ren_fn[SNX_AUDREN_METHODS];
    u32 ren_fn_found;
    int hold, held;
} HleAudio;
/* audio's host side: locks and condition variables, which a save state never holds (hle.h's g_host) */
typedef struct {
    PMutex lk; /* the audio outs, the device's volume, and an hwopus open's count and take */
    /* a game pause: hold asks the clock's thread to stop at the top of its turn, held says it has, both under lk */
    PCond hold_cv;
    /* each audio out's host output as its buffers found it (nn/audio.c), by the out's slot, and a piece of a buffer
       played shorter, both under lk */
    AudioHostQueue held[AUDOUT_MAX];
    u8 shorter[512 * 6 * 2];
} HostAudio;

/* ---- audren.c */
/* an open renderer, named by its slot plus 1 */
typedef struct ARRen {
    u32 used;  /* set while the slot is taken */
    _Atomic u32 state; /* atomic: SNX_AUDREN_STARTED or SNX_AUDREN_STOPPED, which the clock reads in audren_tick */
    u32 sample_rate, sample_count, mix_buffer_count; /* the parameters it was opened with, read back */
    _Atomic u32 limit;                               /* atomic: the rendering time limit, percent, as set */
    _Atomic float voice_drop; /* atomic: as the game set it, read back: no voice is dropped here */
    u32 manual;       /* opened for the game's own execution: no system event */
    u32 rendering_device; /* as asked for, read back */
    u64 manual_event; /* the game's SystemEvent the SDK signals after a manual renderer's frame, 0 for none */
    ARState* s;
    PAudio* out;    /* opened on the first frame with a device sink; NULL before, or without a host device */
    int out_failed; /* the host had no output for it: not asked again */
    int out_started;
} ARRen;
typedef struct {
    /* the renderers, and every renderer's state: an update and a frame never run at once; and the output device's
       volume (audio.c) on each renderer's host output */
    ARRen rens[SNX_AUDREN_MAX];
    u32 ren_next;
    float gain;
    i16 stereo[2 * 1024]; /* a frame is at most 1024 samples (audren_state_new); only the clock's thread */
} HleAudren;
/* audren's host side: locks and condition variables, which a save state never holds (hle.h's g_host), and each
   renderer's queue as the clock found it, by the renderer's slot */
typedef struct {
    PMutex lk;
    AudioHostQueue queued[SNX_AUDREN_MAX];
    i16 shorter[2 * 1024]; /* a frame played shorter (audren_tick), only the clock's thread */
} HostAudren;

/* ---- ldr.c */
#define RO_LIMIT    64
#define RO_SESSIONS 8 /* ldr:ro and ro:1 sessions: a process has one of each, which nn::ro opens once */
typedef struct {
    MemCodeMap map;
    u8 id[32];
} RoNro;
typedef struct {
    u64 address;
    u32 count;
    u8* hashes; /* count hashes, the NRR's own allocation */
} RoNrr;
typedef struct {
    u32 obj;
    int initialized, kind;
    RoNro nro[RO_LIMIT];
    RoNrr nrr[RO_LIMIT];
} RoState;
/* the sessions' states and, the last, the runtime's own: what nn::ro answered by the runtime (nn/ro.c) registers and
   maps, with no session */
#define RO_STATES (RO_SESSIONS + 1)
typedef struct {
    u32 owner;   /* the obj of the session that initialized, 0 for none */
    RoState states[RO_STATES];
    u32 state_next;
} HleLdr;
/* ldr's host side: locks and condition variables, which a save state never holds (hle.h's g_host) */
typedef struct {
    PMutex lock; /* also serializes cloned/domain sessions and initialization across ldr:ro and ro:1 */
} HostLdr;

/* ---- misc.c */
#define APM_CONFIGURATION 0x00020003u /* Config7, the default of both modes */
#define APM_MODES         2           /* nn::apm::PerformanceMode: Normal, Boost */
#define MM_REQUESTS       32
#define MM_SESSIONS       64 /* mm:u sessions: one per GetServiceHandle, which a game makes a few of */
#define NFC_USERS         16 /* nfp's and nfc's IUsers: one each for a game's NFC library */
#define AOC_MAX           2047 /* add-on content indexes, 1 to 2047 */
typedef struct {
    u32 used, id, module, current;
} MmRequest;
/* an mm:u session's clock requests */
typedef struct {
    u32 obj;
    u32 next_id;
    MmRequest req[MM_REQUESTS];
} Mm;
/* an IUser: its nn::nfc::State (0 not initialized, 1 initialized), and the one availability-change event it hands
   out every time, never signaled since no device comes or goes */
typedef struct {
    u32 obj;
    _Atomic u32 state;
    u32 availability;
} NfcUser;
typedef struct {
    u32 apm_config[APM_MODES]; /* each mode's configuration, as a session or SetCpuBoostMode last set it */
    Mm mms[MM_SESSIONS];
    u32 mm_next;
    NfcUser nfc_users[NFC_USERS];
    u32 nfc_user_next;
    int aoc_scanned;
    i32 aoc_count, aoc_index[AOC_MAX];
    u32 irs_shm;
} HleMisc;
/* misc's host side: locks and condition variables, which a save state never holds (hle.h's g_host) */
typedef struct {
    PMutex mm_lock;
    /* the add-on contents installed, scanned once */
    PMutex aoc_lock;
    /* irs's shared memory, made at the first ask */
    PMutex irs_lock;
} HostMisc;


/* ---- set.c */
/* the system settings set:sys keeps for the run, each at first as on a console fresh from the factory (Eden's
   DefaultSystemSettings), the keyboard layout the language's */
typedef struct {
    i32 color_set; /* nn::settings::system::ColorSet: 0 BasicWhite, 1 BasicBlack */
    float vibration;
    u32 keyboard_layout;
    u8 lock_screen, quest, battery_percentage, speaker_auto_mute, layout_set;
} HleSet;
/* sm.c's: the names of the stand-ins for services the runtime doesn't have, kept for the process (IPC's crash ring
   keeps the names of objects already gone) */
#define STAND_IN_NAMES 256 /* more names than Horizon has services */
typedef struct {
    char name[STAND_IN_NAMES][9];
    int n;
} HleSm;
/* sm's host side: locks and condition variables, which a save state never holds (hle.h's g_host) */
typedef struct {
    PMutex lk;
} HostSm;

#endif
