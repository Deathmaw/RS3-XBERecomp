// DirectSound (XDK 4831, 5659 and 5849) on a host software mixer. Buffers and streams are read from guest memory as they play.
#include <algorithm>
#include <atomic>
#include <bit>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <unordered_map>
#include <optional>
#include <vector>

#include "app/app.h"
#include "audio/audio.h"
#include "xbe/xbe.h"
#include "xdk/hle.h"
#include "xdk/dsp_image.h"
#include "xdk/layout.h"

using namespace kernel;

namespace kernel {
extern const xbe::Image* g_image;
}
namespace dispatch {
X86Func* Find(uint32_t guest);
}

// configs written before the SDK knew the name
#ifndef SYM_IDirectSound_SynchPlayback
#define SYM_IDirectSound_SynchPlayback FFFFFF00
#define HAS_IDirectSound_SynchPlayback 0
#endif
#ifndef SYM_IDirectSound_DownloadEffectsImage
#define SYM_IDirectSound_DownloadEffectsImage FFFFFF01
#define HAS_IDirectSound_DownloadEffectsImage 0
#endif
#ifndef SYM_IDirectSound_GetEffectData
#define SYM_IDirectSound_GetEffectData FFFFFF02
#define HAS_IDirectSound_GetEffectData 0
#endif
#ifndef SYM_IDirectSound_CommitEffectData
#define SYM_IDirectSound_CommitEffectData FFFFFF03
#define HAS_IDirectSound_CommitEffectData 0
#endif
#ifndef SYM_IDirectSound_GetOutputLevels
#define SYM_IDirectSound_GetOutputLevels FFFFFF04
#define HAS_IDirectSound_GetOutputLevels 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetPlayRegion
#define SYM_IDirectSoundBuffer_SetPlayRegion FFFFFF05
#define HAS_IDirectSoundBuffer_SetPlayRegion 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetAllParameters
#define SYM_IDirectSoundBuffer_SetAllParameters FFFFFF06
#define HAS_IDirectSoundBuffer_SetAllParameters 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetFormat
#define SYM_IDirectSoundBuffer_SetFormat FFFFFF07
#define HAS_IDirectSoundBuffer_SetFormat 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetOutputBuffer
#define SYM_IDirectSoundBuffer_SetOutputBuffer FFFFFF08
#define HAS_IDirectSoundBuffer_SetOutputBuffer 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetRolloffCurve
#define SYM_IDirectSoundBuffer_SetRolloffCurve FFFFFF09
#define HAS_IDirectSoundBuffer_SetRolloffCurve 0
#endif
#ifndef SYM_IDirectSoundBuffer_StopEx
#define SYM_IDirectSoundBuffer_StopEx FFFFFF0A
#define HAS_IDirectSoundBuffer_StopEx 0
#endif
#ifndef SYM_DirectSoundUseLightHRTF
#define SYM_DirectSoundUseLightHRTF FFFFFF0B
#define HAS_DirectSoundUseLightHRTF 0
#endif
#ifndef SYM_IDirectSoundStream_SetEG
#define SYM_IDirectSoundStream_SetEG FFFFFF0C
#define HAS_IDirectSoundStream_SetEG 0
#endif
#ifndef SYM_IDirectSoundBuffer_Pause
#define SYM_IDirectSoundBuffer_Pause FFFFFF0D
#define HAS_IDirectSoundBuffer_Pause 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetEG
#define SYM_IDirectSoundBuffer_SetEG FFFFFF0E
#define HAS_IDirectSoundBuffer_SetEG 0
#endif
#ifndef SYM_IDirectSound_CreateSoundStream
#define SYM_IDirectSound_CreateSoundStream FFFFFF0F
#define HAS_IDirectSound_CreateSoundStream 0
#endif
#ifndef SYM_CDirectSoundStream_PauseEx
#define SYM_CDirectSoundStream_PauseEx FFFFFF10
#define HAS_CDirectSoundStream_PauseEx 0
#endif
#ifndef SYM_CDirectSoundStream_SetRolloffFactor
#define SYM_CDirectSoundStream_SetRolloffFactor FFFFFF11
#define HAS_CDirectSoundStream_SetRolloffFactor 0
#endif
#ifndef SYM_IDirectSound_GetCaps
#define SYM_IDirectSound_GetCaps FFFFFF12
#define HAS_IDirectSound_GetCaps 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetMode
#define SYM_IDirectSoundBuffer_SetMode FFFFFF13
#define HAS_IDirectSoundBuffer_SetMode 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetDopplerFactor
#define SYM_IDirectSoundBuffer_SetDopplerFactor FFFFFF14
#define HAS_IDirectSoundBuffer_SetDopplerFactor 0
#endif
#ifndef SYM_IDirectSoundBuffer_AddRef
#define SYM_IDirectSoundBuffer_AddRef FFFFFF15
#define HAS_IDirectSoundBuffer_AddRef 0
#endif
#ifndef SYM_IDirectSoundBuffer_GetVoiceProperties
#define SYM_IDirectSoundBuffer_GetVoiceProperties FFFFFF16
#define HAS_IDirectSoundBuffer_GetVoiceProperties 0
#endif
#ifndef SYM_IDirectSoundBuffer_Set3DVoiceData
#define SYM_IDirectSoundBuffer_Set3DVoiceData FFFFFF17
#define HAS_IDirectSoundBuffer_Set3DVoiceData 0
#endif
#ifndef SYM_IDirectSoundBuffer_Use3DVoiceData
#define SYM_IDirectSoundBuffer_Use3DVoiceData FFFFFF18
#define HAS_IDirectSoundBuffer_Use3DVoiceData 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetPitch
#define SYM_IDirectSoundBuffer_SetPitch FFFFFF19
#define HAS_IDirectSoundBuffer_SetPitch 0
#endif
#ifndef SYM_IDirectSoundBuffer_SetLFO
#define SYM_IDirectSoundBuffer_SetLFO FFFFFF1A
#define HAS_IDirectSoundBuffer_SetLFO 0
#endif
#ifndef SYM_CDirectSoundStream_GetVoiceProperties
#define SYM_CDirectSoundStream_GetVoiceProperties FFFFFF1B
#define HAS_CDirectSoundStream_GetVoiceProperties 0
#endif
#ifndef SYM_CDirectSoundStream_Set3DVoiceData
#define SYM_CDirectSoundStream_Set3DVoiceData FFFFFF1C
#define HAS_CDirectSoundStream_Set3DVoiceData 0
#endif
#ifndef SYM_CDirectSoundStream_Use3DVoiceData
#define SYM_CDirectSoundStream_Use3DVoiceData FFFFFF1D
#define HAS_CDirectSoundStream_Use3DVoiceData 0
#endif
#ifndef SYM_CDirectSoundStream_SetPitch
#define SYM_CDirectSoundStream_SetPitch FFFFFF1E
#define HAS_CDirectSoundStream_SetPitch 0
#endif
#ifndef SYM_CDirectSoundStream_SetLFO
#define SYM_CDirectSoundStream_SetLFO FFFFFF1F
#define HAS_CDirectSoundStream_SetLFO 0
#endif
#ifndef SYM_CDirectSoundStream_SetOutputBuffer
#define SYM_CDirectSoundStream_SetOutputBuffer FFFFFF20
#define HAS_CDirectSoundStream_SetOutputBuffer 0
#endif
#ifndef SYM_IDirectSound_SetAllParameters
#define SYM_IDirectSound_SetAllParameters FFFFFF21
#define HAS_IDirectSound_SetAllParameters 0
#endif
#ifndef SYM_DirectSoundGetSampleTime
#define SYM_DirectSoundGetSampleTime FFFFFF22
#define HAS_DirectSoundGetSampleTime 0
#endif

namespace dsound {
void SoundSummary(const char* why);  // below: the 30 s summary (F7 sound check)
}
namespace {

constexpr hle::Va kStreamVtable = SYM(DSound_StreamVtable);  // CDirectSoundStream XMediaObject vtable
constexpr hle::Va kStreamVtable2 = SYM(DSound_StreamVtable2);
constexpr uint32_t kPacketPending = 0x8000000A, kFlushed = 0x80004004;  // E_PENDING, E_ABORT

struct Packet {
    uint32_t data, size, completed_ptr, status_ptr, context;
    uint32_t used = 0;
};

// DSMIXBIN numbers the host mixes by name
enum MixBin : uint32_t {
    kFrontLeft,
    kFrontRight,
    kCentre,
    kSub,
    kBackLeft,
    kBackRight,
    kCrosstalkFrontLeft,
    kCrosstalkFrontRight,
    kCrosstalkBackLeft,
    kCrosstalkBackRight,
    kFirstSend,  // effect sends from here up
};
constexpr uint32_t kBins = dsp::kBins;
constexpr uint32_t kInvalidCall = 0x88780032u;  // DSERR_INVALIDCALL
constexpr uint32_t kMaxChannels = 8;
// rows of a voice's mix: its channels, then a mono 3D voice's two ears
constexpr uint32_t kLeftEar = kMaxChannels;
constexpr uint32_t kRightEar = kMaxChannels + 1;
constexpr uint32_t kRows = kMaxChannels + 2;
constexpr uint32_t kEarLength = 64;  // past the longest interaural delay, 31 samples

// gain of each row on each mix bin
struct Gains {
    float bin[kRows][kBins];
};

struct Voice {
    uint32_t obj = 0;
    bool stream = false;
    int refs = 1;
    // format
    uint16_t tag = 1, channels = 1, bits = 16, align = 2;
    uint32_t rate = 48000;
    // buffer
    // play region in bytes from data, loop region in bytes from the play region
    uint32_t data = 0, bytes = 0, loop_start = 0, loop_len = 0, play_start = 0, play_len = 0;
    uint32_t owned = 0;  // memory the library made for the buffer
    bool playing = false, looping = false, paused = false;
    bool sync = false;  // held until IDirectSound_SynchPlayback
    bool active = false, ending = false;  // stream: took a packet since it went quiet, quiet again once they run out
    // a stream flushed while it played reports PLAYING (starved) until then, as a console voice takes a moment to stop:
    // XACT then frees the stopped cue in a later update, not inside the stop. Freed at once, the next cue played took
    // its address and the old cue's last notification stopped it (a line's name piece in Rendezvous; 2026-11-18)
    uint64_t stopping_until = 0;
    bool on = false;  // stream: its voice was started by Pause (resume, pause or synch pause) before any packet came
    // stream: an asynchronous FlushEx is under way, so packets submitted now come back flushed, unplayed, until the
    // title sets the stream up again (Pause, SetFormat, a plain flush)
    bool flushing = false;
    double pos = 0;  // frames
    uint32_t freq = 0;
    // stream
    uint32_t max_packets = 1, callback = 0, context = 0;
    std::deque<Packet> packets;
    // levels
    float volume = 1, headroom = 1;
    // DS3DVOICEDATA from the title's own 3D pass (XACT), used instead of the voice's 3D parameters when on
    bool use_data = false;
    uint32_t voice_data[14] = {};
    uint8_t nbins = 0, bin[8] = {};
    int32_t bin_mb[32] = {};  // by mix bin
    std::vector<float> curve;  // rolloff
    bool is3d = false;
    bool mute_far = false;  // DSBCAPS_MUTE3DATMAXDISTANCE: silent past its max distance
    bool dense = false;     // its sample is playing on kDenseVoices or more voices this block (MarkDense)
    int category = 0;       // audio::SoundCategory of its data this block (SoundCategoryOf), logged by F9
    int told = 0;           // the category the game said when it gave the data or played it (audio::Starting)
    uint32_t flags = 0;     // DSBCAPS, as made (logged by F9)
    uint32_t mode = 0;  // DS3DMODE: 1 head relative, 2 disabled
    float p[3] = {}, min_dist = 1, max_dist = 1e9f;
    float rolloff = -1;  // the stream's own rolloff factor (SetRolloffFactor), below 0: the listener's
    float i3dl2_direct = 1, i3dl2_room = 1;  // SetI3DL2Source: the direct and room levels (obstruction, occlusion)
    float i3dl2_hf = 1;      // ... and the highs past that (the HF levels, obstruction and occlusion in full), a ratio
    float hf_low[8] = {};    // its per channel low pass state, for that split (MixVoice)
    Gains gain = {};  // the last block's gains, the next block ramps from them
    bool has_gain = false;
    // Submixes: a DSBCAPS_MIXIN buffer plays what the voices whose output buffer it is send it, each block, in
    // place of data of its own (XACT's 3D voices: the sources send their dry sound to a submix that carries the 3D
    // mix bins, and their reverb and LFE sends through their own bins)
    bool mixin = false;
    bool fed = false;            // a submix: something was sent to it this block
    bool fed_last = false;       // ... and the block before (its flush block follows the last one fed)
    std::vector<float> sub_in;   // a submix: this block's input, frames x its channels
    uint32_t output = 0;         // a source: the submix its dry sound also goes to (SetOutputBuffer), 0 for none
    float dry = 0;               // a source: the last block's level into its submix
    bool has_dry = false;
    // a mono 3D voice's interaural delay in samples and its recent samples
    float itd = 0;
    float ear[kEarLength] = {};
    uint32_t ear_pos = 0;
    // ADPCM block cache: the block read last and the one read before it, a frame between two blocks reads both
    int64_t block[2] = {-1, -1};
    uint8_t last = 0;  // decoded[last] holds block[last]
    int16_t decoded[2][65 * 8];
    int start_slot = -1;  // F7 sound check: its entry in g_starts while it is young (StartRecord), -1 none
    double src_e = 0, src_d = 0;  // F7 sound check: its own signal's energy and its sample to sample steps' (roughness)
    float src_prev = 0;
    // de-click: frames mixed since its start, its level and last output sample (its own signal x its loudest
    // gain), the render block it was last mixed in
    uint32_t pop_n = 0;
    float pop_level = 0, pop_last = 0;
    uint64_t pop_block = 0;
    // de-click: frames left of the fade after the game stopped it (still mixed till then), and where it stopped
    uint32_t stopping = 0;
    double stop_pos = 0;
    // ... and played again from the start while sounding: its old position goes on under the new start, fading out
    uint32_t tail = 0;
    double tail_pos = 0;
    // its output at the last frame mixed, per bin, and its signal then: a cut (pause, a stream run dry, a stop at once,
    // freed) leaves these decaying to zero (Decay) in place of a step
    float out_last[kBins] = {};
    float last_row[kRows] = {};
    bool out_cut = false;  // its last block ended early and left a decay already
    // a 3D sound just played, held until the title's next CommitDeferredSettings (its place and its submix's come with
    // it); started at once, its first block played at its voice's last place and level, then was moved: a 10 ms burst
    // of its attack, the pops (log: every parked-with-input jump fed by a sound 0.010 s in; user 2026-12-01)
    bool wait_commit = false;
    uint64_t wait_since = 0;
};

uint64_t g_block = 0;  // render blocks so far

// A cut sound's last output per bin, decaying to zero over ~3 ms, added after the voices (de-click for what stops
// in one sample with no warning: GR2 pausing its loading music at a mission's start, 0.13 at the speakers; user
// 2026-12-01)
struct Decay {
    float v[kBins];
    uint32_t start;  // the frame of this block it begins at
};
std::vector<Decay> g_decays;
constexpr float kDecayStep = 0.97f;  // per output frame: 1% left after ~150 frames (3 ms)
void AddDecay(const Voice& v, uint32_t start) {
    Decay d;
    float most = 0;
    for (uint32_t b = 0; b < kBins; b++) d.v[b] = v.out_last[b], most = std::max(most, std::fabs(d.v[b]));
    d.start = start;
    if (most > 1e-4f) g_decays.push_back(d);
}

// 3D settings sent DS3D_DEFERRED, waiting for IDirectSound_CommitDeferredSettings: per voice (by object) and the
// listener's
std::vector<std::pair<uint32_t, std::function<void(Voice&)>>> g_deferred_voice;
std::vector<std::function<void()>> g_deferred_listener;
bool g_commit_seen = false;  // the title commits its 3D settings (then 3D sounds wait for the commit to start)
void Defer(Voice& v, uint32_t apply, std::function<void(Voice&)> f) {
    if (apply & 1) g_deferred_voice.emplace_back(v.obj, std::move(f));
    else f(v);
}
void DeferListener(uint32_t apply, std::function<void()> f) {
    if (apply & 1) g_deferred_listener.push_back(std::move(f));
    else f();
}

// De-click: a sound starts, ends and stops with a 2 ms fade. GR2 plays voice lines as word clips one after another
// (consecutive samples in its bank, ~0.3 s each), each starting and ending away from zero: a click at every join,
// and more from sounds stopped mid-way (F7 pop finder: 0.02-0.05 jumps at the speakers in quiet scenes; user's
// pops with only ambience and voices, 2026-11-30). The envelopes the console's voices have (SetEG) are not played.
constexpr uint32_t kDeclick = 96;  // output frames, 2 ms
// the game stops a buffer: one mixed just now and away from zero fades out over kDeclick first (still mixed, its
// position put back after), the rest stop at once
void StopFaded(Voice& v) {
    if (v.playing && !v.paused && v.pop_block + 1 >= g_block && v.pop_last > 0.002f) {
        if (!v.stopping) v.stop_pos = v.pos;
        v.stopping = kDeclick;
    }
    v.playing = false;
}

// F7 sound check (SoundCheck): the last sounds started, each with the loudest it was mixed at in its first seconds,
// and how many voices were made and let go: a sound heard too quiet on a later mission load (user, 2026-11-28) shows
// its level next to the same sound's on a good load, and a voice leak across loads shows in the counts
struct StartRecord {
    uint64_t ms = 0;
    uint32_t obj = 0, data = 0, bytes = 0, flags = 0, rate = 0, mode = 0, output = 0;
    uint32_t play_start = 0, play_len = 0, freq = 0;  // its sample: where in the data it plays (GR2 plays one 5 MB bank)
    uint32_t mixed = 0;  // blocks mixed in its first seconds (0: never reached the mixer)
    float rough = 0;     // its own decoded signal's roughness: RMS of steps / RMS (white noise ~1.4, a clean sound far less)
    uint16_t tag = 0;    // its format (0x69 Xbox ADPCM, 1 PCM)
    uint16_t channels = 0;
    bool stream = false, is3d = false, use_data = false, looping = false;
    float volume = 0, headroom = 0;
    float peak = 0;      // the loudest bin gain it was mixed at (its submix's speakers not included)
    float dry = 0;       // a source: the loudest level it sent into its submix
    float sub_att = -1;  // ... and that submix's 3D distance attenuation then (-1: no submix)
    float dist = -1;     // its (or its submix's) distance from the listener when it was loudest
};
std::array<StartRecord, 64> g_starts;
// F7 sound check: the output's last 4 s by block (each Render call, 10 ms or so): its peak, its RMS and the RMS of the
// difference between one sample and the next (the high end: static and crackle show as a burst of it), front pair
struct OutBlock {
    uint64_t ms = 0;
    float peak = 0, rms = 0, hf = 0;
};
std::array<OutBlock, 512> g_out;
size_t g_out_next = 0;
size_t g_start_next = 0;
uint64_t g_made_buffers = 0, g_made_streams = 0, g_freed_buffers = 0, g_freed_streams = 0;
constexpr uint64_t kStartWatchMs = 3000;  // how long a start's levels are followed

struct Done {
    uint32_t voice, callback, context, packet_context, status;
};

std::recursive_mutex g_lock;
std::map<uint32_t, Voice> g_voices;
float g_listener[3] = {}, g_front[3] = {0, 0, 1}, g_top[3] = {0, 1, 0};
// the listener's rolloff factor (IDirectSound_SetRolloffFactor): how fast sound falls past the min distance
float g_rolloff = 1;
// Completed packets' callbacks, run as the XDK runs them: in DirectSoundDoWork on the title's thread, so they never
// overlap the title's own stream code. A stream flushed or released runs its own at once, before it is gone.
std::deque<Done> g_done;
std::condition_variable_any g_done_cv;
thread_local std::vector<Done> t_flushed;  // run by the STREAM call that flushed them, once g_lock is let go
std::atomic<int64_t> g_pumped{0};          // the last DirectSoundDoWork, steady ms
bool g_started = false;
uint32_t g_ds = 0;
// IDirectSound_SetMixBinHeadroom: the voice processor halves a bin per step, 1 for every bin but the last by default
uint8_t g_bin_headroom[kBins] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0};
struct Segment {
    uint32_t at;
    uint32_t bytes;
};
std::vector<Segment> g_effect_states;  // each effect's state segment of the downloaded image

void ForgetBlocks(Voice& v) {
    v.block[0] = -1;
    v.block[1] = -1;
}

float Db(int32_t hundredths) { return hundredths <= -10000 ? 0.0f : std::pow(10.0f, hundredths / 2000.0f); }

uint32_t FramesOf(const Voice& v, uint32_t bytes) {
    if (v.tag == 0x69) return bytes / (36u * v.channels) * 64;  // WAVE_FORMAT_XBOX_ADPCM
    return bytes / std::max<uint32_t>(v.align, 1);
}
uint32_t BytesOf(const Voice& v, uint32_t frames) {
    if (v.tag == 0x69) return frames / 64 * 36 * v.channels;
    return frames * v.align;
}

const int kIndex[16] = {-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8};
const int kStep[89] = {7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
                       31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
                       130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
                       544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
                       2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
                       9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};

// one 36 byte per channel IMA block, the voice plays 64 of its 65 frames
void DecodeBlock(const uint8_t* b, int ch, int16_t* out) {
    for (int c = 0; c < ch; c++) {
        int pred = int16_t(b[c * 4] | b[c * 4 + 1] << 8), idx = std::min<int>(b[c * 4 + 2], 88);
        out[c] = int16_t(pred);
        const uint8_t* d = b + ch * 4;
        for (int k = 0; k < 8; k++)
            for (int j = 0; j < 8; j++) {
                int n = (d[(k * ch + c) * 4 + j / 2] >> ((j & 1) * 4)) & 15;
                int step = kStep[idx], diff = step >> 3;
                if (n & 1) diff += step >> 2;
                if (n & 2) diff += step >> 1;
                if (n & 4) diff += step;
                pred = std::clamp(n & 8 ? pred - diff : pred + diff, -32768, 32767);
                idx = std::clamp(idx + kIndex[n], 0, 88);
                out[(1 + k * 8 + j) * ch + c] = int16_t(pred);
            }
    }
}

// the decoded ADPCM block at guest address at, decoded once while it stays in the cache
const int16_t* DecodedBlock(Voice& v, int64_t at) {
    for (uint8_t k = 0; k < 2; k++) {
        if (v.block[k] != at) continue;
        v.last = k;
        return v.decoded[k];
    }
    uint8_t k = v.last ^ 1;  // the slot not read last
    DecodeBlock(static_cast<const uint8_t*>(HostPtr(uint32_t(at))), std::min<int>(v.channels, 8), v.decoded[k]);
    v.block[k] = at;
    v.last = k;
    return v.decoded[k];
}

// sample of channel c at frame f of memory starting at data
float Sample(Voice& v, uint32_t data, uint32_t f, int c) {
    c = std::min<int>(c, v.channels - 1);
    const uint8_t* p = static_cast<const uint8_t*>(HostPtr(data));
    if (v.tag == 0x69) {
        int64_t at = int64_t(data) + int64_t(f / 64) * 36 * v.channels;
        return DecodedBlock(v, at)[(f % 64) * v.channels + c] / 32768.0f;
    }
    if (v.bits == 8) return (p[f * v.align + c] - 128) / 128.0f;
    int16_t s;
    std::memcpy(&s, p + f * v.align + c * 2, 2);
    return s / 32768.0f;
}

void Complete(Voice& v, Packet& pk, uint32_t status) {
    if (pk.completed_ptr) W32(pk.completed_ptr, status == 0 ? pk.size : pk.used);
    if (pk.status_ptr) W32(pk.status_ptr, status);
    if (v.callback) {
        g_done.push_back({v.obj, v.callback, v.context, pk.context, status});
        g_done_cv.notify_one();
    } else if (pk.context) {
        if (ObjectRef e = FromHandle(pk.context)) SetEvent(*e);
    }
}

// A voice with no speaker bin and no effects image plays its loudest bin on the front pair; with speaker bins the
// crosstalk bins join their speakers and effect sends are dropped. Without the title's image nothing reads them.
void RouteWithoutImage(const Voice& v, Gains& g) {
    bool speakers = false;
    for (uint32_t s = 0; s < v.nbins; s++) speakers |= v.bin[s] < kFirstSend && v.bin[s] != kSub;
    if (!v.nbins) speakers = true;
    for (auto& row : g.bin) {
        if (!speakers) {
            float loudest = *std::max_element(row, row + kBins);
            std::fill(row, row + kBins, 0.0f);
            row[kFrontLeft] = loudest;
            row[kFrontRight] = loudest;
            continue;
        }
        row[kFrontLeft] += row[kCrosstalkFrontLeft];
        row[kFrontRight] += row[kCrosstalkFrontRight];
        row[kBackLeft] += row[kCrosstalkBackLeft];
        row[kBackRight] += row[kCrosstalkBackRight];
        std::fill(row + kCrosstalkFrontLeft, row + kBins, 0.0f);
    }
}

// The library gives every hardware voice (two channels) a run of n / voices slots. A stereo voice plays its left
// channel on even slots and its right on odd ones.
uint32_t ChannelOfSlot(const Voice& v, uint32_t voice, uint32_t slot) {
    uint32_t voice_channels = std::min<uint32_t>(v.channels - voice * 2, 2);
    return voice * 2 + slot % voice_channels;
}

// each channel's level on each bin; the voice processor divides a bin by 2^headroom, which the image may undo
Gains SlotGains(const Voice& v) {
    static const uint8_t kSpeakerBins[6] = {0, 1, 2, 3, 4, 5};  // no mix bins given: the speakers in order
    uint32_t channels = std::min<uint32_t>(v.channels, kMaxChannels);
    uint32_t voices = (channels - 1) / 2 + 1;
    const uint8_t* bin = v.nbins ? v.bin : kSpeakerBins;
    uint32_t n = v.nbins ? v.nbins : std::min<uint32_t>(voices * 2, 6);
    uint32_t per = std::max<uint32_t>(n / voices, 1);
    bool image = dsp::Loaded();
    Gains g = {};
    for (uint32_t k = 0; k < voices; k++) {
        for (uint32_t s = k * per; s < (k + 1) * per && s < n; s++) {
            uint32_t b = bin[s];
            float level = Db(v.bin_mb[b]) * v.volume * v.headroom;
            if (image) level = std::ldexp(level, -g_bin_headroom[b]);
            g.bin[ChannelOfSlot(v, k, s)][b] += level;
        }
    }
    return g;
}

// A 3D voice as the library's 3D pass sees it. Its levels have no left/right term: a mono voice's two ears differ
// by the interaural delay, and on a stereo console the back crosstalk pair is silent.
struct Place {
    bool on = false;
    float att = 1;      // distance, every bin
    float direct = 1;   // I3DL2 source: the direct path (speakers and crosstalk), obstruction and occlusion in it
    float room = 1;     // ... and the sends (reverb), occlusion in it
    float front = 1;    // crosstalk front pair
    float back = 0;     // crosstalk back pair
    float centre = 1;   // centre bin
    float azimuth = 0;  // degrees, plus to the right
    float elevation = 0;
};

float Dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// the library's octant estimate of the angle of along from across: 45 degrees where they are equal
float OctantAngle(float along, float across) {
    float a = std::fabs(along);
    float s = std::fabs(across);
    if (a > s) return 45 * s / a;
    if (s > 0) return 90 - 45 * a / s;
    return 0;
}

float Azimuth(const float d[3], const float front[3], const float right[3]) {
    float ahead = Dot(d, front);
    float side = Dot(d, right);
    float deg = OctantAngle(ahead, side);
    if (ahead < 0) deg = 180 - deg;
    return side < 0 ? -deg : deg;
}

float Elevation(const float d[3], const float front[3], const float right[3], const float top[3]) {
    float flat = std::hypot(Dot(d, front), Dot(d, right));
    float up = Dot(d, top);
    float deg = OctantAngle(flat, up);
    return up < 0 ? -deg : deg;
}

// interaural delay in samples by azimuth in steps of 3 degrees at elevation 0, the far ear's HRTF delay
float Itd(float azimuth) {
    static const uint8_t kDelay[61] = {0,  2,  3,  4,  4,  5,  6,  9,  10, 11, 12, 12, 13, 14, 17, 18,
                                       19, 20, 21, 21, 22, 23, 24, 25, 26, 28, 29, 29, 31, 30, 30, 31,
                                       30, 28, 27, 28, 27, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15,
                                       14, 13, 13, 12, 11, 8,  7,  6,  6,  3,  2,  2,  0};
    constexpr int kStep = 3;
    if (!(std::fabs(azimuth) <= 180)) return 0;
    int deg = int(std::fabs(azimuth) + kStep / 2.0f) / kStep * kStep;
    float delay = kDelay[deg / kStep];
    return azimuth < 0 ? -delay : delay;
}

// A voice whose fifth bin is the centre shares the front with it below 45 degrees: 0.7071 cos^2(2a) and
// 0.8409 cos(2a) by whole degrees of azimuth and elevation
void ShareCentre(Place& at) {
    constexpr float kRadiansPerDegree = 0.017453293f;
    constexpr int kCentreLimit = 45;
    int az = int(std::fabs(at.azimuth));
    int el = int(std::fabs(at.elevation));
    if (az >= kCentreLimit || el >= kCentreLimit) {
        at.centre = 0;
        return;
    }
    float both = std::cos(2 * az * kRadiansPerDegree) * std::cos(2 * el * kRadiansPerDegree);
    at.centre *= 0.7071f * both;
    at.front *= 1 - 0.5f * both * both;
}

// Share of a 3D voice for the crosstalk pair behind, by power, as the library splits it: none to 45 degrees, half at
// 90, all from 135, drawn towards half and half within half a unit of the head
float BackShare(float azimuth, float elevation, float dist) {
    float a = std::fabs(azimuth) / 90;
    float e = std::fabs(elevation) / 90;
    float back = std::clamp(0.5f - (1 - a) * (1 - e), 0.0f, 1.0f);
    if (dist < 0.5f) back = ((back - 0.5f) * dist + 1) * 0.5f;
    return back;
}

// distance attenuation, 1.0 inside the min distance: min / distance, or the voice's rolloff curve
float Attenuation(const Voice& v, float dist) {
    if (dist <= v.min_dist) return 1;
    // DS3D's rolloff: min / (min + factor (distance - min)), held at the max distance. Ghost Recon 2's distant
    // battle (~400 m, min 20, max 100) was heard at 20% with the factor left at 1 (user: on the console only the rain
    // is heard there; 2026-11-25)
    if (v.curve.empty()) {
        float factor = v.rolloff >= 0 ? v.rolloff : g_rolloff;
        float d = std::min(dist, v.max_dist);
        return v.min_dist / std::max(v.min_dist + factor * (d - v.min_dist), 1e-6f);
    }
    if (v.max_dist <= v.min_dist) return 1;
    // points spread evenly from min to max distance, 1.0 at min
    float at = (std::min(dist, v.max_dist) - v.min_dist) / (v.max_dist - v.min_dist) * v.curve.size();
    size_t i = std::min(size_t(at), v.curve.size() - 1);
    float from = i ? v.curve[i - 1] : 1.0f;
    return from + (v.curve[i] - from) * (at - i);
}

// DS3DVOICEDATA dwords: mB levels, pitch, I3DL2 levels and degrees
constexpr uint32_t kDataDistance = 1;
constexpr uint32_t kDataCone = 2;
constexpr uint32_t kDataFront = 5;
constexpr uint32_t kDataCentre = 6;
constexpr uint32_t kDataDirect = 7;
constexpr uint32_t kDataRoom = 8;
constexpr uint32_t kDataPitch = 9;
constexpr uint32_t kDataAzimuth = 10;
constexpr uint32_t kDataElevation = 11;

// the title's 3D pass already did distance, cone and the centre share
Place DataPlace(const Voice& v) {
    Place at;
    at.on = true;
    at.att = Db(int32_t(v.voice_data[kDataDistance])) * Db(int32_t(v.voice_data[kDataCone]));
    at.front = Db(int32_t(v.voice_data[kDataFront]));
    at.centre = Db(int32_t(v.voice_data[kDataCentre]));
    at.azimuth = std::bit_cast<float>(v.voice_data[kDataAzimuth]);
    at.elevation = std::bit_cast<float>(v.voice_data[kDataElevation]);
    return at;
}

Place Locate(const Voice& v) {
    static const float kAhead[3] = {0, 0, 1};
    static const float kRight[3] = {1, 0, 0};
    static const float kUp[3] = {0, 1, 0};
    if (v.use_data) return DataPlace(v);
    Place at;
    if (!v.is3d || v.mode == 2) return at;
    at.direct = v.i3dl2_direct;
    at.room = v.i3dl2_room;
    at.on = true;
    bool relative = v.mode == 1;  // the position is already in listener space
    float d[3] = {v.p[0], v.p[1], v.p[2]};
    for (int i = 0; i < 3 && !relative; i++) d[i] -= g_listener[i];
    float dist = std::sqrt(Dot(d, d));
    at.att = v.mute_far && dist > v.max_dist ? 0.0f : Attenuation(v, dist);
    // past the max distance, faded out over a quarter of it more (GameInfo::sound_fade_past_max)
    if (app::kGame.sound_fade_past_max && dist > v.max_dist && v.max_dist < 1e8f)
        at.att *= std::clamp(1 - (dist - v.max_dist) / (v.max_dist * 0.25f), 0.0f, 1.0f);
    float right[3] = {g_top[1] * g_front[2] - g_top[2] * g_front[1], g_top[2] * g_front[0] - g_top[0] * g_front[2],
                      g_top[0] * g_front[1] - g_top[1] * g_front[0]};
    const float* front = relative ? kAhead : g_front;
    const float* side = relative ? kRight : right;
    const float* top = relative ? kUp : g_top;
    at.azimuth = Azimuth(d, front, side);
    at.elevation = Elevation(d, front, side, top);
    // a surround console splits the crosstalk pairs, a stereo one plays the front alone
    if (audio::IsSurround()) {
        float back = BackShare(at.azimuth, at.elevation, dist);
        at.front = std::sqrt(1 - back);
        at.back = std::sqrt(back);
    }
    at.centre = at.front;
    if (v.nbins >= 5 && v.bin[4] == kCentre) ShareCentre(at);
    return at;
}

float BinScale(const Place& at, uint32_t b) {
    if (!at.on) return 1;
    float level = b >= 10 ? at.room : at.direct;  // the sends (10 on) take the room level, the rest the direct
    if (b == kCentre) return at.att * at.centre * level;
    if (b == kCrosstalkFrontLeft || b == kCrosstalkFrontRight) return at.att * at.front * level;
    if (b == kCrosstalkBackLeft || b == kCrosstalkBackRight) return at.att * at.back * level;
    return at.att * level;
}

// a mono 3D voice's crosstalk bins play its ears: the left bins the left ear, the right bins the right one
void SplitEars(Gains& g) {
    static const uint32_t kLeft[2] = {kCrosstalkFrontLeft, kCrosstalkBackLeft};
    static const uint32_t kRight[2] = {kCrosstalkFrontRight, kCrosstalkBackRight};
    for (int k = 0; k < 2; k++) {
        std::swap(g.bin[0][kLeft[k]], g.bin[kLeftEar][kLeft[k]]);
        std::swap(g.bin[0][kRight[k]], g.bin[kRightEar][kRight[k]]);
    }
}

Gains Levels(const Voice& v, const Place& at) {
    Gains g = SlotGains(v);
    for (auto& row : g.bin) {
        for (uint32_t b = 0; b < kBins; b++) row[b] *= BinScale(at, b);
    }
    if (at.on && v.channels == 1) SplitEars(g);
    if (!dsp::Loaded()) RouteWithoutImage(v, g);
    // a sound placed at NaN goes silent alone; its NaN gain would silence the whole mix
    for (auto& row : g.bin) {
        for (float& gain : row) {
            if (!std::isfinite(gain)) gain = 0;
        }
    }
    return g;
}

// a row's level on one bin, ramped across the block: levels follow the game once a frame, stepped a fast turn clicks
struct Lane {
    uint32_t row;
    uint32_t bin;
    float gain;
    float step;
};

// the levels the block can hear; one zero at both ends of its ramp adds nothing to the mix
std::vector<Lane> AudibleLanes(const Gains& from, const Gains& to, uint32_t frames) {
    std::vector<Lane> lanes;
    for (uint32_t r = 0; r < kRows; r++) {
        for (uint32_t b = 0; b < kBins; b++) {
            float a = from.bin[r][b];
            float z = to.bin[r][b];
            if (a != 0 || z != 0) lanes.push_back({r, b, a, (z - a) / float(frames)});
        }
    }
    return lanes;
}

// the voice's recent samples, the ear further from the sound reads them later
void PushEar(Voice& v, float x) {
    v.ear[v.ear_pos % kEarLength] = x;
    v.ear_pos++;
}
float EarAt(const Voice& v, float delay) {
    float back = std::max(delay, 0.0f);
    uint32_t whole = uint32_t(back);
    float part = back - float(whole);
    float now = v.ear[(v.ear_pos - 1 - whole) % kEarLength];
    float before = v.ear[(v.ear_pos - 2 - whole) % kEarLength];
    return now + (before - now) * part;
}

// a stream goes quiet: the synch hold ends, a started one loses its pause as well
void Deactivate(Voice& v) {
    v.sync = false;
    if (v.active || v.on) v.active = v.on = v.paused = v.ending = false;
}

// where a frame and the one after it are read from, for interpolation
struct Cursor {
    uint32_t data;
    uint32_t f;
    uint32_t next_data;
    uint32_t next_f;
};

// the stream's frame at its position, none once its packets ran out
std::optional<Cursor> StreamFrame(Voice& v) {
    uint32_t f = uint32_t(v.pos);
    while (!v.packets.empty() && f >= FramesOf(v, v.packets.front().size)) {
        Packet pk = v.packets.front();
        v.packets.pop_front();
        pk.used = pk.size;
        Complete(v, pk, 0);
        v.pos -= FramesOf(v, pk.size);
        f = uint32_t(v.pos);
    }
    if (v.packets.empty()) {
        v.pos = 0;
        if (v.ending) Deactivate(v);
        return std::nullopt;
    }
    Packet& pk = v.packets.front();
    Cursor at = {pk.data, f, pk.data, f};
    if (f + 1 < FramesOf(v, pk.size)) {
        at.next_f = f + 1;
    } else if (v.packets.size() > 1) {
        at.next_data = v.packets[1].data;
        at.next_f = 0;
    }
    return at;
}

// the buffer's frame at its position, looping or stopping at the end of its region; none once stopped
std::optional<Cursor> BufferFrame(Voice& v) {
    uint32_t f = uint32_t(v.pos);
    uint32_t start = v.looping ? FramesOf(v, v.loop_start) : 0;
    uint32_t end = FramesOf(v, v.looping ? v.loop_start + v.loop_len : v.play_len);
    if (f >= end) {
        if (!v.looping || end <= start) {
            v.playing = false;
            v.pos = 0;
            return std::nullopt;
        }
        v.pos = start + std::fmod(v.pos - start, double(end - start));
        f = uint32_t(v.pos);
    }
    if (!v.data) return std::nullopt;
    uint32_t base = v.data + v.play_start;
    Cursor at = {base, f, base, f};
    if (f + 1 < end) {
        at.next_f = f + 1;
    } else if (v.looping) {
        at.next_f = start;
    }
    return at;
}

// a source's level into its submix: its volume and headroom, and the direct path level of the title's 3D pass
float DryGain(const Voice& v) {
    float g = v.volume * v.headroom;
    if (v.use_data) g *= Db(int32_t(v.voice_data[kDataDirect]));
    return g;
}

// A source with a submix (SetOutputBuffer) is heard on the speakers through it: on the console the output buffer
// takes the place of the voice's speaker and crosstalk bins; its sends (reverb, effects) and LFE stay its own (XACT's
// 3D sources keep their reverb and LFE that way). Kept as well, GR2's sources (every speaker at full level, besides
// the submix that places them) made a wall of distant gunfire and helicopters.
void DropSpeakers(Gains& g) {
    for (auto& row : g.bin)
        for (uint32_t b = 0; b < kFirstSend; b++)
            if (b != kSub) row[b] = 0;
}

// F9's level meter: each stage's RMS over about the last second (dB of full scale)struct Meters {    float direct = 0, reverb = 0, out = 0, limited = 0;} g_meter;void Meter(float& level, const float* bins, uint32_t frames, uint32_t from, uint32_t to) {    double sum = 0;    for (uint32_t i = 0; i < frames; i++)        for (uint32_t b = from; b < to; b++) {            float x = bins[size_t(i) * kBins + b];            sum += double(x) * x;        }    float block = float(sum / std::max<uint32_t>(frames, 1));    float k = std::min(1.0f, float(frames) / float(audio::kRate));    level += (block - level) * k;}float MeterDb(float power) { return power > 1e-12f ? 10.0f * std::log10(power) : -120.0f; }
// F9's level meter: each stage's mean power over about the last second (shown in dB of full scale)
struct Meters {
    float direct = 0, reverb = 0, out = 0, limited = 0;
} g_meter;
void Meter(float& level, const float* bins, uint32_t frames, uint32_t from, uint32_t to) {
    double sum = 0;
    for (uint32_t i = 0; i < frames; i++)
        for (uint32_t b = from; b < to; b++) {
            float x = bins[size_t(i) * kBins + b];
            sum += double(x) * x;
        }
    float block = float(sum / std::max<uint32_t>(frames, 1));
    float k = std::min(1.0f, float(frames) / float(audio::kRate));
    level += (block - level) * k;
}
float MeterDb(float power) { return power > 1e-12f ? 10.0f * std::log10(power) : -120.0f; }

// Dense voices: one sample playing on many voices at once. GR2's rain is ~60 voices playing one drop sample a few ms
// apart; at full level they sat over the squad's speech and the gunfire (the other GR2 port found the same and plays
// them at 0.6). Set once for every machine, not a setting.
constexpr uint32_t kDenseVoices = 8;
constexpr float kAmbience = 0.6f;

// each block: a voice is dense when kDenseVoices or more playing voices read the same sample data
void MarkDense() {
    std::unordered_map<uint32_t, uint32_t> count;
    for (auto& [obj, v] : g_voices) {
        v.dense = false;
        if (v.mixin || v.stream || !v.playing || v.paused || !v.data) continue;
        count[v.data + v.play_start]++;
    }
    std::unordered_map<uint32_t, bool> fed;  // submixes a playing source sends to
    for (auto& [obj, v] : g_voices) {
        if (v.mixin || v.stream || !v.playing || v.paused) continue;
        if (v.output) fed[v.output] = true;
        if (v.data) v.dense = count[v.data + v.play_start] >= kDenseVoices;
    }
    // GR2's distant battle (the opening of its second mission): ~60 3D submixes fed at the same two spots ~400 m off,
    // each at its 20% past max distance, together near full scale over everything. kDenseVoices or more fed 3D
    // submixes at one place (a 2 m grid) are dense too.
    auto cell = [](const Voice& v) {
        auto c = [](float x) { return uint32_t(int32_t(std::floor(x / 2.0f)) & 0x3FF); };
        return c(v.p[0]) | c(v.p[1]) << 10 | c(v.p[2]) << 20;
    };
    std::unordered_map<uint32_t, uint32_t> place;
    for (auto& [obj, v] : g_voices)
        if (v.mixin && v.is3d && fed.count(obj)) place[cell(v)]++;
    for (auto& [obj, v] : g_voices)
        if (v.mixin && v.is3d && fed.count(obj)) v.dense = place[cell(v)] >= kDenseVoices;
}

// The sub (LFE) cut above 120 Hz, as the console's Dolby Digital encoder does to it (its LFE channel carries 120 Hz
// and below): titles send whole sounds to the LFE bin (GR2's gunfire and explosions), and passed on full range to a
// 5.1 / 7.1 device they crackled out of the sub (crackle meter: 200-294 clicks a second on the LFE alone, steps up to
// 1.27; user's static pops, 2026-11-30). A 2nd order Butterworth low pass.
void SubLowPass(float* bins, uint32_t frames) {
    static float z1 = 0, z2 = 0;
    static float b0, b1, b2, a1, a2;
    static bool made = false;
    if (!made) {
        constexpr double kPi = 3.14159265358979323846, kCut = 120.0, kQ = 0.70710678;
        double w = 2 * kPi * kCut / audio::kRate, alpha = std::sin(w) / (2 * kQ), c = std::cos(w), a0 = 1 + alpha;
        b0 = float((1 - c) / 2 / a0), b1 = float((1 - c) / a0), b2 = b0;
        a1 = float(-2 * c / a0), a2 = float((1 - alpha) / a0);
        made = true;
    }
    for (uint32_t i = 0; i < frames; i++) {  // transposed direct form II
        float& x = bins[size_t(i) * kBins + kSub];
        float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        x = y;
    }
}

// The speakers' output: a stereo linked limiter (instant attack, ~120 ms release, ceiling 0.9) instead of the hard
// clip the device would give. GR2's combat runs the mix to 3-4.6x full scale for seconds (the other GR2 port's
// capture); clipped, the gunfire and explosions buried everything else as distortion. Quiet passages are untouched.
void Limiter(float* bins, uint32_t frames) {
    constexpr float kCeiling = 0.9f;
    static float gain = 1.0f, sub_gain = 1.0f;
    const float release = 1.0f / (0.12f * float(audio::kRate));
    for (uint32_t i = 0; i < frames; i++) {
        float* f = bins + size_t(i) * kBins;
        float peak = 0;
        for (uint32_t c = 0; c < audio::kChannels; c++)  // a sample that is not a number would hold the limiter at
            if (!std::isfinite(f[c])) f[c] = 0;          // 0 for good: silence
        // the sub left out of the peak: GR2's rumble (helicopters, explosions) is ~20 LFE only voices at full level,
        // which the stereo downmix drops; measured, it ducked the whole mix to silence (the player's gun cut out)
        for (uint32_t c = 0; c < audio::kChannels; c++)
            if (c != kSub) peak = std::max(peak, std::fabs(f[c]));
        float want = peak > kCeiling ? kCeiling / peak : 1.0f;
        gain = want < gain ? want : gain + (want - gain) * release;
        for (uint32_t c = 0; c < audio::kChannels; c++)
            if (c != kSub) f[c] *= gain;
        // ... and the sub by a limiter of its own: left out of the one above it went past full scale in explosions
        // and the device clipped it (pops; F7 and the crackle meter, user, 2026-11-29)
        float s = std::fabs(f[kSub]);
        float want_sub = s > kCeiling ? kCeiling / s : 1.0f;
        sub_gain = want_sub < sub_gain ? want_sub : sub_gain + (want_sub - sub_gain) * release;
        f[kSub] *= sub_gain;
    }
}

// adds the voice to the bins, frames of kBins interleaved, its levels ramped across the block; with sub, its dry
// sound to that submix's input as well. A submix reads its input in place of data.
uint64_t SoundMs();  // below
// F7 sound check: a sound starting (a buffer's Play, a stream's first packet after quiet) gets an entry
void StartRecordNew(Voice& v) {
    StartRecord& r = g_starts[g_start_next % g_starts.size()];
    // the entry's last owner, if still followed, lets go of it
    if (r.obj) {
        auto it = g_voices.find(r.obj);
        if (it != g_voices.end() && it->second.start_slot == int(g_start_next % g_starts.size())) it->second.start_slot = -1;
    }
    r = {};
    r.ms = SoundMs();
    r.obj = v.obj;
    r.data = v.data;
    r.bytes = v.bytes;
    r.play_start = v.play_start;
    r.play_len = v.play_len;
    r.freq = v.freq;
    r.flags = v.flags;
    r.rate = v.rate;
    r.channels = v.channels;
    r.stream = v.stream;
    r.is3d = v.is3d;
    r.use_data = v.use_data;
    r.looping = v.looping;
    r.mode = v.mode;
    r.output = v.output;
    r.volume = v.volume;
    r.headroom = v.headroom;
    r.tag = v.tag;
    v.src_e = v.src_d = 0;
    v.src_prev = 0;
    v.pop_n = 0;
    v.start_slot = int(g_start_next % g_starts.size());
    g_start_next++;
}
// ... and in its first seconds the loudest it is mixed at (MixVoice, each block)
void StartRecordMix(Voice& v, const Gains& g, float dry, Voice* sub, const Place& at) {
    if (v.start_slot < 0) return;
    StartRecord& r = g_starts[size_t(v.start_slot)];
    if (r.obj != v.obj || SoundMs() - r.ms > kStartWatchMs) {
        v.start_slot = -1;
        return;
    }
    float peak = 0;
    for (const auto& row : g.bin)
        for (float x : row) peak = std::max(peak, x);
    float loud = std::max(peak, dry);
    if (loud >= std::max(r.peak, r.dry)) {
        auto distance = [](const Voice& w) {
            float d = 0;
            for (int i = 0; i < 3; i++) d += (w.p[i] - g_listener[i]) * (w.p[i] - g_listener[i]);
            return std::sqrt(d);
        };
        if (sub) {
            r.sub_att = Locate(*sub).att;
            r.dist = sub->is3d ? distance(*sub) : -1;
        } else {
            r.dist = v.is3d && at.on ? distance(v) : -1;
        }
    }
    r.mixed++;
    r.rough = v.src_e > 1e-9 ? float(std::sqrt(v.src_d / v.src_e)) : 0.0f;
    r.play_start = v.play_start;  // set after the start too
    r.play_len = v.play_len;
    r.freq = v.freq;
    r.peak = std::max(r.peak, peak);
    r.dry = std::max(r.dry, dry);
    r.volume = v.volume;  // as it plays (set after the start too)
    r.use_data = v.use_data;
    r.output = v.output;
}

// the game's volume for each sound category this block (audio::SoundLevel, read once a block in Render)
float g_level[audio::kSoundCategories] = {1, 1, 1, 1, 1, 1};

// a voice's sound category: the file its data was read from (audio::SoundDataCategory), as the game sorted it. No
// guessing from how it plays: GR2's rapid fire plays on many voices at once and its automatic fire loops (F9, 2026-12-07)
int SoundCategoryOf(const Voice& v) {
    if (v.mixin || !audio::SortsSounds()) return audio::kSoundOther;
    if (v.told) return v.told;
    uint32_t addr = v.stream ? (v.packets.empty() ? 0 : v.packets.front().data) : v.data + v.play_start;
    int c = addr ? audio::SoundDataCategory(addr) : audio::kSoundOther;
    return c;
}

void MixVoice(Voice& v, float* bins, uint32_t frames, Voice* sub = nullptr) {
    if (!v.mixin && v.out_cut) v.pop_n = 0;  // back after a cut (pause, a stream run dry): faded in again
    if (!v.mixin && v.pop_n == 0) {  // a new sound: no ear history or high cut state from the last one on this voice
        std::fill(std::begin(v.ear), std::end(v.ear), 0.0f);
        std::fill(std::begin(v.hf_low), std::end(v.hf_low), 0.0f);
    }
    Place at = Locate(v);
    Gains target = Levels(v, at);
    if (sub) DropSpeakers(target);  // its speakers come from its submix
    // ... and its sends (reverb, the effects bins) carry its submix's 3D level: GR2's distant battle shots also send
    // bin 25 at 0 mB from the source itself, which skipped the submix's distance and was heard at full level, loud and
    // distorted, with nothing firing near (user, F6 test, 2026-11-25)
    if (sub && sub->is3d) {
        Place far = Locate(*sub);
        for (auto& row : target.bin)
            for (uint32_t b = kFirstSend; b < kBins; b++) row[b] *= BinScale(far, b);
    }
    if (v.dense)  // one sample many voices play (GR2's rain): turned down, see MarkDense
        for (auto& row : target.bin)
            for (float& x : row) x *= kAmbience;
    // the game's volume for its kind of sound (the overlay's Audio sliders), on every bin: its sends go with it
    v.category = SoundCategoryOf(v);
    float level = g_level[v.category];
    if (level != 1.0f)
        for (auto& row : target.bin)
            for (float& x : row) x *= level;
    float itd = Itd(at.azimuth);
    if (!v.has_gain) {
        v.gain = target;
        v.itd = itd;
    }
    v.has_gain = true;
    std::vector<Lane> lanes = AudibleLanes(v.gain, target, frames);
    bool ears = at.on && v.channels == 1;
    float itd_step = (itd - v.itd) / float(frames);
    uint32_t channels = std::min<uint32_t>(v.channels, kMaxChannels);
    uint32_t read = ears ? 1u : 0u;  // the channels a lane plays, a bit each
    for (const Lane& lane : lanes) {
        if (lane.row < kMaxChannels) read |= 1u << lane.row;
    }
    uint32_t sub_channels = sub ? std::max<uint32_t>(std::min<uint32_t>(sub->channels, kMaxChannels), 1) : 0;
    float dry_to = sub ? DryGain(v) * (v.dense ? kAmbience : 1.0f) * level : 0;
    if (!v.has_dry) v.dry = dry_to;
    float dry_step = (dry_to - v.dry) / float(frames);
    if (sub) read |= (1u << channels) - 1;
    double rate = double(v.freq ? v.freq : v.rate) / audio::kRate;
    if (!v.mixin) {  // de-click: its loudest gain at the speakers this block (through its submix: dry x distance)
        float lvl = 0;
        for (const auto& row : target.bin)
            for (uint32_t b = 0; b < kFirstSend; b++) lvl = std::max(lvl, row[b]);
        if (sub) lvl = std::max(lvl, dry_to * (sub->is3d ? Locate(*sub).att : 1.0f));
        v.pop_level = lvl;
    }
    uint32_t mixed_frames = 0;
    v.block[v.last ^ 1] = -1;  // the title may have rewritten that block's memory since the last mix
    for (uint32_t i = 0; i < frames; i++) {
        float row[kRows] = {};
        if (v.mixin) {
            if (v.sub_in.size() < size_t(frames) * channels) break;
            for (uint32_t c = 0; c < channels; c++) row[c] = v.sub_in[size_t(i) * channels + c];
        } else {
            std::optional<Cursor> cursor = v.stream ? StreamFrame(v) : BufferFrame(v);
            if (!cursor) break;
            float t = float(v.pos - cursor->f);
            for (uint32_t c = 0; c < channels; c++) {
                if (!(read >> c & 1)) continue;
                float x = Sample(v, cursor->data, cursor->f, int(c));
                row[c] = x + (Sample(v, cursor->next_data, cursor->next_f, int(c)) - x) * t;
            }
            {  // de-click (kDeclick): fade in at the start, out before a buffer's end and after a stop
                float env = 1.0f;
                if (v.pop_n < kDeclick) env = float(v.pop_n + 1) / kDeclick;
                if (!v.stream && !v.looping) {
                    double left = (double(FramesOf(v, v.play_len)) - v.pos) / rate;
                    if (left < kDeclick) env *= float(std::max(left, 0.0) / kDeclick);
                }
                if (v.stopping) env *= float(v.stopping) / kDeclick;
                if (env < 1.0f)
                    for (uint32_t c = 0; c < channels; c++) row[c] *= env;
                if (v.tail && !v.stream && v.data) {  // a restart's old sound, fading out over kDeclick
                    uint32_t end = FramesOf(v, v.looping ? v.loop_start + v.loop_len : v.play_len);
                    uint32_t tf = uint32_t(v.tail_pos), base = v.data + v.play_start;
                    if (tf + 1 < end) {
                        float t = float(v.tail_pos - tf), g = float(v.tail) / kDeclick;
                        for (uint32_t c = 0; c < channels; c++) {
                            if (!(read >> c & 1)) continue;
                            float x = Sample(v, base, tf, int(c));
                            row[c] += (x + (Sample(v, base, tf + 1, int(c)) - x) * t) * g;
                        }
                    }
                    v.tail_pos += rate;
                    v.tail--;
                }
            }
            v.pop_n++;  // frames since its start (the de-click fade in counts them)
            mixed_frames++;
            {  // F7 sound check: its own signal's roughness (first channel, as resampled)
                float d = row[0] - v.src_prev;
                v.src_e += double(row[0]) * row[0];
                v.src_d += double(d) * d;
                v.src_prev = row[0];
            }
        }
        // I3DL2's highs (5 kHz up) turned down by the HF levels past the lows (i3dl2_hf): an obstructed or occluded
        // voice loses its crack and keeps a rumble, as the console's filter does (Ghost Recon 2's distant battle
        // behind the hills: gunfire booms broke through at the lows' level alone; user, 2026-11-25)
        if (v.i3dl2_hf < 0.99f) {
            constexpr float kHfSplit = 0.48f;  // one pole low pass at 5 kHz, 48 kHz output
            for (uint32_t c = 0; c < channels && c < 8; c++) {
                v.hf_low[c] += kHfSplit * (row[c] - v.hf_low[c]);
                row[c] = v.hf_low[c] + (row[c] - v.hf_low[c]) * v.i3dl2_hf;
            }
        }
        if (sub) {
            v.dry += dry_step;
            float* in = &sub->sub_in[size_t(i) * sub_channels];
            for (uint32_t c = 0; c < sub_channels; c++) {
                // a mono submix takes the channels' average, a wider one each channel (the last for the rest)
                float x = sub_channels == 1 && channels > 1 ? (row[0] + row[1]) * 0.5f : row[std::min(c, channels - 1)];
                in[c] += x * v.dry;
            }
            sub->fed = true;
        }
        if (ears) {
            v.itd += itd_step;
            PushEar(v, row[0]);
            row[kLeftEar] = EarAt(v, v.itd);
            row[kRightEar] = EarAt(v, -v.itd);
        }
        float* frame = bins + size_t(i) * kBins;
        for (Lane& lane : lanes) {
            lane.gain += lane.step;
            frame[lane.bin] += row[lane.row] * lane.gain;
        }
        std::copy(row, row + kRows, v.last_row);
        v.pos += rate;
        if (v.stopping && --v.stopping == 0) {  // its stop fade done: stopped where the game stopped it
            v.pos = v.stop_pos;
            break;
        }
    }
    {  // its output at the last frame mixed, per bin (the lanes' gains are at that frame)
        std::fill(std::begin(v.out_last), std::end(v.out_last), 0.0f);
        for (const Lane& lane : lanes) v.out_last[lane.bin] += v.last_row[lane.row] * lane.gain;
        v.out_cut = !v.mixin && mixed_frames < frames && !v.stopping;
        if (v.out_cut) AddDecay(v, mixed_frames);  // ran out mid block: decays from there
    }
    if (!v.mixin) {  // its last sample at the speakers, for a stop next block (StopFaded: still sounding?)
        float last = std::fabs(v.src_prev) * v.pop_level;
        v.pop_last = mixed_frames < frames ? 0.0f : last;
        v.pop_block = g_block;
    }
    v.gain = target;
    v.itd = itd;
    v.dry = dry_to;
    v.has_dry = sub != nullptr;
    StartRecordMix(v, target, sub ? dry_to : 0.0f, sub, at);  // F7 sound check
}

void Render(float* out, uint32_t frames) {
    static std::vector<float> bins;  // the output thread alone renders
    bins.assign(size_t(frames) * kBins, 0.0f);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    // submixes start each block empty; the voices feeding them mix first, then the submixes play what they got
    for (auto& [obj, v] : g_voices) {
        if (!v.mixin) continue;
        v.sub_in.assign(size_t(frames) * std::max<uint32_t>(std::min<uint32_t>(v.channels, kMaxChannels), 1), 0.0f);
        v.fed = false;
    }
    MarkDense();
    for (int c = 0; c < audio::kSoundCategories; c++) g_level[c] = audio::SoundLevel(c);
    dsp::SetReverbLevel(g_level[audio::kSoundReverb]);
    g_block++;
    for (auto& [obj, v] : g_voices) {
        bool mixes = !v.mixin && !v.paused && !v.sync && (v.stream || v.playing || v.stopping);
        if (!v.mixin && !mixes && v.pop_block + 1 == g_block && !v.out_cut) {  // cut since the last block: decays
            AddDecay(v, 0);
            v.out_cut = true;
        }
    }
    for (auto& [obj, v] : g_voices) {
        if (v.mixin || v.paused || v.sync || (!v.stream && !v.playing && !v.stopping)) continue;
        if (v.wait_commit) {  // held for the commit (a safety: 100 ms at most)
            if (SoundMs() - v.wait_since < 100) continue;
            v.wait_commit = false;
        }
        Voice* sub = nullptr;
        if (v.output) {
            auto it = g_voices.find(v.output);
            if (it != g_voices.end() && it->second.mixin) sub = &it->second;
        }
        MixVoice(v, bins.data(), frames, sub);
    }
    // A submix plays one block more after its feed stops, its input silent: its delayed ear (ITD, up to 31 samples
    // behind) plays out instead of being cut mid wave, and its ear history and high cut state end silent, so a sound
    // fed to it later does not start from the last one's samples. Kept as they were, both clicked on one side, the
    // pairs of a 3D sound (F7 captures: one sided jumps of 0.07-0.2 with nothing else; user's pops, 2026-12-01).
    for (auto& [obj, v] : g_voices) {
        if (!v.mixin || v.paused) continue;
        bool flush = !v.fed && v.fed_last;
        v.fed_last = v.fed;
        if (!v.fed && !flush) continue;
        MixVoice(v, bins.data(), frames);
    }
    for (Decay& d : g_decays) {  // the cut sounds' last output, decaying (AddDecay)
        for (uint32_t i = d.start; i < frames; i++) {
            float* frame = bins.data() + size_t(i) * kBins;
            for (uint32_t b = 0; b < kBins; b++) frame[b] += d.v[b], d.v[b] *= kDecayStep;
        }
        d.start = 0;
    }
    std::erase_if(g_decays, [](const Decay& d) {
        for (float x : d.v)
            if (std::fabs(x) > 1e-5f) return false;
        return true;
    });
    Meter(g_meter.direct, bins.data(), frames, 0, kFirstSend);  // speakers and crosstalk, before the effects
    Meter(g_meter.reverb, bins.data(), frames, 10, 11);          // the reverb send
    if (dsp::Loaded()) dsp::Run(bins.data(), frames);
    Meter(g_meter.out, bins.data(), frames, 0, audio::kChannels);
    SubLowPass(bins.data(), frames);
    Limiter(bins.data(), frames);
    Meter(g_meter.limited, bins.data(), frames, 0, audio::kChannels);
    {  // a crackle meter: sudden jumps between one output sample and the next (clicks) and samples at full scale,
       // counted per second and logged when any (crackling at a mission's start; user, 2026-11-28)
        static float prev[audio::kChannels] = {};
        static uint32_t clicks = 0, full = 0, full_on[audio::kChannels] = {}, clicks_on[audio::kChannels] = {};
        static float biggest = 0;
        static uint64_t second = 0;
        constexpr float kClick = 0.5f;  // a step of half the full scale in one sample: no real sound does that
        double sum = 0, sum_hf = 0;
        float block_peak = 0;
        for (uint32_t i = 0; i < frames; i++)
            for (uint32_t c = 0; c < audio::kChannels; c++) {
                float x = bins[size_t(i) * kBins + c], step = std::fabs(x - prev[c]);
                if (step > kClick) clicks++, clicks_on[c]++;
                biggest = std::max(biggest, step);
                if (std::fabs(x) >= 0.999f) full++, full_on[c]++;
                if (c < 2) {  // the front pair: the block's history for the F7 check
                    sum += double(x) * x;
                    sum_hf += double(step) * step;
                    block_peak = std::max(block_peak, std::fabs(x));
                }
                prev[c] = x;
            }
        uint64_t now = SoundMs();
        {
            OutBlock& b = g_out[g_out_next++ % g_out.size()];
            uint32_t n = std::max<uint32_t>(frames * 2, 1);
            b = {now, block_peak, float(std::sqrt(sum / n)), float(std::sqrt(sum_hf / n))};
        }
        if (now - second >= 1000) {
            if (clicks || full) {
                std::string by;  // per speaker (FL FR C LFE BL BR ...): clicks / at full scale
                for (uint32_t c = 0; c < audio::kChannels; c++)
                    by += " " + std::to_string(clicks_on[c]) + "/" + std::to_string(full_on[c]);
                LOGR("sound: crackle meter: %u clicks (largest step %.2f), %u samples at full scale in the last second; "
                     "by channel (clicks/full):%s",
                     clicks, biggest, full, by.c_str());
            }
            clicks = full = 0;
            std::fill(std::begin(clicks_on), std::end(clicks_on), 0u);
            std::fill(std::begin(full_on), std::end(full_on), 0u);
            biggest = 0;
            second = now;
        }
    }
    {  // F7 sound check: the sound system's state into the log every 30 s, a timeline across mission loads
        static uint64_t next = 0;
        uint64_t now = SoundMs();
        if (now >= next) {
            next = now + 30000;
            if (now > 0) dsound::SoundSummary("every 30 s");
        }
    }
    // the speaker bins in their order, the output folds them for the device
    static_assert(kFrontLeft == 0 && kBackRight + 1 == audio::kChannels);
    for (uint32_t i = 0; i < frames; i++) {
        std::copy_n(&bins[size_t(i) * kBins], audio::kChannels, out + size_t(i) * audio::kChannels);
    }
}

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void Run(X86Context& ctx, const std::vector<Done>& done) {
    for (const Done& d : done) CallGuest(ctx, d.callback, {d.context, d.packet_context, d.status});
}

void Start() {
    if (g_started) return;
    g_started = true;
    audio::StartOutput(Render);
    // for a title that never calls DirectSoundDoWork: its callbacks come from here instead
    StartHostThread("dsound", [](X86Context& ctx) {
        constexpr int64_t kPumpMs = 250;
        for (;;) {
            std::vector<Done> done;
            {
                std::unique_lock<std::recursive_mutex> lock(g_lock);
                g_done_cv.wait_for(lock, std::chrono::milliseconds(50));
                if (NowMs() - g_pumped < kPumpMs) continue;
                done.assign(g_done.begin(), g_done.end());
                g_done.clear();
            }
            Run(ctx, done);
        }
    });
}

// WAVEFORMATEX
void ReadFormat(Voice& v, uint32_t wfx) {
    if (!wfx) return;
    v.tag = R16(wfx);
    v.channels = std::max<uint16_t>(R16(wfx + 2), 1);
    v.rate = R32(wfx + 4);
    v.align = std::max<uint16_t>(R16(wfx + 12), 1);
    v.bits = R16(wfx + 14);
    if (v.tag != 1 && v.tag != 0x69) LOG_FIRST(8, "dsound: format tag %X not supported", v.tag);
}

// DSMIXBINS: the voice's bins and their volumes
void SetBins(Voice& v, uint32_t mixbins) {
    v.nbins = 0;  // none listed: front left and right
    if (!mixbins) return;
    uint32_t n = std::min<uint32_t>(R32(mixbins), 8), pairs = R32(mixbins + 4);
    for (uint32_t i = 0; i < n; i++) {
        v.bin[i] = R32(pairs + i * 8) & 31;
        v.bin_mb[v.bin[i]] = int32_t(R32(pairs + i * 8 + 4));
    }
    v.nbins = uint8_t(n);
}
// volumes only, the bins stay
void SetBinVolumes(Voice& v, uint32_t mixbins) {
    if (!mixbins) return;
    uint32_t n = std::min<uint32_t>(R32(mixbins), 32), pairs = R32(mixbins + 4);
    for (uint32_t i = 0; i < n; i++) v.bin_mb[R32(pairs + i * 8) & 31] = int32_t(R32(pairs + i * 8 + 4));
}
// The library copies only the dwords whose flag is set: 1 [1], 2 [2], 4 [3,4], 8 [5,6], 0x10 [7,8], 0x20 [9],
// 0x40 [10,11], 0x80 [12,13]
void ReadVoiceData(Voice& v, uint32_t data) {
    static const uint8_t kFirst[8] = {1, 2, 3, 5, 7, 9, 10, 12};
    static const uint8_t kCount[8] = {1, 1, 2, 2, 2, 1, 2, 2};
    uint32_t flags = R32(data);
    if (!(flags & 0xFF)) return;
    v.voice_data[0] = flags;
    for (uint32_t bit = 0; bit < 8; bit++) {
        if (!(flags >> bit & 1)) continue;
        for (uint32_t k = kFirst[bit]; k < kFirst[bit] + kCount[bit]; k++) v.voice_data[k] = R32(data + k * 4);
    }
}

// DSVOICEPROPS: the mix bins and their volumes (unused pairs bin -1 at -10000), pitch, then the 3D voice data
void WriteVoiceProps(const Voice& v, uint32_t props) {
    constexpr uint32_t kPairs = 8;
    uint32_t voices = (std::min<uint32_t>(v.channels, kMaxChannels) - 1) / 2 + 1;
    uint32_t n = v.nbins ? v.nbins : std::min<uint32_t>(voices * 2, 6);
    W32(props, n);
    for (uint32_t i = 0; i < kPairs; i++) {
        uint32_t bin = v.nbins ? v.bin[i] : i;
        W32(props + 4 + i * 8, i < n ? bin : 0xFFFFFFFFu);
        W32(props + 8 + i * 8, i < n ? uint32_t(v.bin_mb[bin & 31]) : uint32_t(-10000));
    }
    static const uint32_t kData[5] = {kDataDistance, kDataCone, kDataPitch, kDataDirect, kDataRoom};
    W32(props + 0x44, 0);
    for (uint32_t i = 0; i < 5; i++) W32(props + 0x48 + i * 4, v.use_data ? v.voice_data[kData[i]] : 0);
}

// lPitch is 1/4096 octaves from 48 kHz
uint32_t PitchToFrequency(uint32_t pitch) {
    return uint32_t(std::lround(audio::kRate * std::exp2(int32_t(pitch) / 4096.0)));
}

// 600 mB unless 3D or a mix in or effect in buffer
float DefaultHeadroom(uint32_t flags) { return flags & 0x382010 ? 1.0f : Db(-600); }

Voice* Find(uint32_t obj) {
    auto it = g_voices.find(obj);
    return it == g_voices.end() ? nullptr : &it->second;
}

// The last sound events, for F9 (DumpRecentSound; dialogue heard missing with its subtitle shown, user 2026-11-18):
// buffers made, filled, played and stopped, streams made and fed (a stream's packets counted on one line)
struct SoundEvent {
    uint64_t ms = 0;
    uint32_t obj = 0;
    uint32_t count = 0;
    char text[160] = {};
};
std::array<SoundEvent, 1024> g_sound_events{};
size_t g_sound_next = 0;
std::unordered_map<uint32_t, uint64_t> g_stream_born;  // when each stream was made (NoteStreamCall)
uint64_t SoundMs() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
template <typename... T>
void NoteSound(uint32_t obj, const char* fmt, T... args) {
    char text[160];
    std::snprintf(text, sizeof(text), fmt, args...);
    SoundEvent& last = g_sound_events[(g_sound_next + g_sound_events.size() - 1) % g_sound_events.size()];
    if (last.obj == obj && !std::strcmp(last.text, text)) {  // the same again (a stream's packets): counted
        last.count++;
        last.ms = SoundMs();
        return;
    }
    SoundEvent& e = g_sound_events[g_sound_next++ % g_sound_events.size()];
    e.ms = SoundMs();
    e.obj = obj;
    e.count = 1;
    std::memcpy(e.text, text, sizeof(text));
}

// a voice's outputs for NoteSound: each mix bin and its volume in millibels (the effects' bins included)
std::string BinsText(const Voice& v) {
    std::string s;
    char b[24];
    if (!v.nbins) return " bins: front L/R";
    s = " bins:";
    for (uint32_t i = 0; i < v.nbins; i++) {
        std::snprintf(b, sizeof(b), " %u@%d", v.bin[i], v.bin_mb[v.bin[i]]);
        s += b;
    }
    return s;
}

// A 3D voice's I3DL2 source (DSI3DL2BUFFER: direct, direct HF, room, room HF (mB), room rolloff, obstruction HF level
// (mB) and its LF ratio, occlusion the same): the levels of its direct path and its room (reverb) send. The title
// mutes what terrain or walls stand in front of through obstruction and occlusion; the low frequencies take the HF
// level times the LF ratio, which is what is kept here (the HF filtering is not done). Ignored before: Ghost Recon
// 2's distant battle, behind hills, played on at its distance level (the console plays only the rain; 2026-11-25)
// w: the structure's first 9 words, read when the call came (a deferred one is applied at the commit, when the
// title's structure, often on its stack, holds something else: read then, levels of inf silenced the whole mix)
struct I3DL2Words {
    uint32_t w[9] = {};
};
I3DL2Words ReadI3DL2(uint32_t p) {
    I3DL2Words r;
    for (uint32_t i = 0; p && i < 9; i++) r.w[i] = R32(p + i * 4);
    return r;
}
void SetI3DL2(Voice& v, const I3DL2Words& in) {
    auto mb = [&](uint32_t off) { return float(int32_t(in.w[off / 4])); };
    auto fl = [&](uint32_t off) { return std::bit_cast<float>(in.w[off / 4]); };
    float obstruction = mb(0x14) * fl(0x18), occlusion = mb(0x1C) * fl(0x20);
    float direct = std::max(mb(0x00) + obstruction + occlusion, -10000.0f);
    float room = std::max(mb(0x08) + occlusion, -10000.0f);
    if (!std::isfinite(direct) || !std::isfinite(room)) return;  // not levels: one inf silenced the whole mix
    v.i3dl2_direct = std::pow(10.0f, direct / 2000.0f);
    v.i3dl2_room = std::pow(10.0f, room / 2000.0f);
    // the highs: the direct HF level and the obstruction and occlusion HF levels in full, over the lows above
    float hf = std::max(mb(0x00) + mb(0x04) + mb(0x14) + mb(0x1C), -10000.0f);
    v.i3dl2_hf = std::min(std::pow(10.0f, (hf - direct) / 2000.0f), 1.0f);
    static int told = 0;
    if (told < 16 && (direct < -1 || room < -1)) {
        told++;
        LOGR("dsound: I3DL2 source %08X: direct %.0f room %.0f, obstruction %.0f x %.2f, occlusion %.0f x %.2f mB",
             v.obj, mb(0x00), mb(0x08), mb(0x14), fl(0x18), mb(0x1C), fl(0x20));
    }
}

// Diagnostic: the most 3D voices (DSBCAPS_CTRL3D buffers and streams) alive at once. The console has 64 hardware 3D
// voices; a title asking for more gets an error there. Logged at each new high (Ghost Recon 2's distant battle,
// silent on the console; 2026-11-25)
void Note3DVoices() {
    static size_t most = 0;
    size_t n = 0, mixin = 0;
    for (const auto& [obj, v] : g_voices)
        if (v.is3d) n++, mixin += v.mixin;
    if (n > most && (n % 8 == 0 || n > 56)) LOGR("dsound: %zu 3D voices alive (%zu submixes)", n, mixin);
    most = std::max(most, n);
}

uint32_t NewBuffer(uint32_t desc, uint32_t out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    uint32_t obj = mem::AllocSystem(0x40);
    std::memset(HostPtr(obj), 0, 0x40);
    Voice& v = g_voices[obj];
    g_made_buffers++;  // F7 sound check
    v.obj = obj;
    uint32_t flags = R32(desc + 4), bytes = R32(desc + 8);  // DSBUFFERDESC: size, flags, bytes, format, mix bins
    ReadFormat(v, R32(desc + 12));
    SetBins(v, R32(desc + 16));
    v.is3d = flags & 0x10;  // DSBCAPS_CTRL3D
    v.mixin = flags & 0x2000;  // DSBCAPS_MIXIN
    v.mute_far = flags & 0x20000;  // DSBCAPS_MUTE3DATMAXDISTANCE
    Note3DVoices();
    v.flags = flags;
    v.headroom = DefaultHeadroom(flags);
    if (bytes) {
        v.data = v.owned = mem::AllocContiguous(bytes, 0, 0xFFFFFFFF, 4);
        v.bytes = v.play_len = v.loop_len = bytes;
    }
    // NoteSound(obj, "buffer made: format %X, %u ch, %u Hz, %u bytes%s", v.tag, v.channels, v.rate, bytes, v.is3d ? ", 3D" : "");
    W32(out, obj);
    return 0;
}

// the effect's state segment when offset and size lie inside it, else 0
uint32_t EffectState(uint32_t effect, uint32_t offset, uint32_t size) {
    if (effect >= g_effect_states.size()) return 0;
    const Segment& state = g_effect_states[effect];
    if (offset > state.bytes || size > state.bytes - offset) return 0;
    return state.at;
}

float F32(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

}  // namespace

// F9: the last sound events into the log, oldest first, with how long ago (NoteSound)
namespace dsound {
void DumpRecentSound() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint64_t now = SoundMs();
    uint32_t buffers = 0, playing = 0, looping = 0, streams = 0, fed = 0;
    for (const auto& [obj, v] : g_voices) {
        if (v.stream) {
            streams++;
            fed += !v.packets.empty();
        } else {
            buffers++;
            playing += v.playing;
            looping += v.playing && v.looping;
        }
    }
    LOGR("sound: now %u buffers (%u playing, %u of them looping), %u streams (%u with packets queued)", buffers, playing,
         looping, streams, fed);
    // every voice playing now: its level as heard (volume, headroom, 3D distance), its bins and 3D set up, loudest
    // first: what drowns the rest out
    LOGR("sound: listener at %.1f %.1f %.1f", g_listener[0], g_listener[1], g_listener[2]);
    LOGR("sound: levels over the last second (dB, sum of the channels): direct %.1f, reverb send %.1f, output %.1f, after the limiter %.1f", MeterDb(g_meter.direct), MeterDb(g_meter.reverb), MeterDb(g_meter.out), MeterDb(g_meter.limited));
    struct Heard {
        float loudest;
        std::string text;
    };
    std::vector<Heard> heard;
    for (const auto& [obj, v] : g_voices) {
        bool live = v.mixin ? v.fed : v.stream ? !v.packets.empty() : v.playing;
        if (!live) continue;
        Place at = Locate(v);
        Gains g = Levels(v, at);
        auto sub = v.output ? g_voices.find(v.output) : g_voices.end();
        if (sub != g_voices.end() && sub->second.mixin) DropSpeakers(g);  // its speakers come from its submix
        float loudest = 0;
        for (const auto& row : g.bin)
            for (float x : row) loudest = std::max(loudest, x);
        std::string bins;
        for (uint32_t s = 0; s < v.nbins; s++) {
            char t[24];
            std::snprintf(t, sizeof t, " %u@%d", v.bin[s], v.bin_mb[v.bin[s]]);
            bins += t;
        }
        char line[480];
        std::snprintf(line, sizeof line,
                      "%08X %s%s%s flags %X %uch %uHz vol %.2f head %.2f bins%s | 3d %d mode %u data %d at %.1f %.1f %.1f "
                      "min %.1f max %.1f att %.2f i3dl2 %.2f/%.2f | mixin %d out %08X | heard %.3f%s | %s at %.0f%%",
                      obj, v.stream ? "stream" : "buffer", v.looping ? " loop" : "", v.paused ? " paused" : v.sync ? " held" : "", v.flags, v.channels, v.freq, v.volume,
                      v.headroom, bins.c_str(), v.is3d, v.mode, v.use_data, v.p[0], v.p[1], v.p[2], v.min_dist,
                      v.max_dist, at.on ? at.att : 1.0f, v.i3dl2_direct, v.i3dl2_room, v.mixin, v.output, loudest, v.dense ? " dense" : "",
                      audio::SoundCategoryName(SoundCategoryOf(v)), g_level[SoundCategoryOf(v)] * 100.0f);
        heard.push_back({loudest, line});
    }
    std::sort(heard.begin(), heard.end(), [](const Heard& a, const Heard& b) { return a.loudest > b.loudest; });
    LOGR("sound: %zu voices playing now, loudest first", heard.size());
    for (const Heard& h : heard) LOGR("sound:   %s", h.text.c_str());
    LOGR("sound: the last sound events, oldest first");
    for (size_t i = 0; i < g_sound_events.size(); i++) {
        const SoundEvent& e = g_sound_events[(g_sound_next + i) % g_sound_events.size()];
        if (!e.count) continue;
        LOGR("sound: -%.1fs %08X %s%s", (now - e.ms) / 1000.0, e.obj, e.text,
             e.count > 1 ? (" x" + std::to_string(e.count)).c_str() : "");
    }
}
// F7 sound check and the 30 s summary: the sound system's state as one line (counts, what was made and let go: a
// leak across mission loads shows as alive counts that keep growing)
void SoundSummary(const char* why) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t buffers = 0, streams = 0, mixins = 0, d3 = 0, playing = 0, fed = 0, sources = 0;
    for (const auto& [obj, v] : g_voices) {
        if (v.mixin) mixins++;
        else if (v.stream) streams++;
        else buffers++;
        d3 += v.is3d;
        playing += !v.stream && v.playing;
        fed += v.stream && !v.packets.empty();
        sources += v.output != 0;
    }
    std::string head;
    for (uint32_t b = 0; b < kBins; b++)
        if (g_bin_headroom[b] != (b + 1 == kBins ? 0 : 1)) head += " " + std::to_string(b) + "=" + std::to_string(g_bin_headroom[b]);
    LOGR("sound summary (%s): alive %u buffers, %u streams, %u submixes (%u 3D, %u sending to a submix); %u buffers "
         "playing, %u streams fed; made %llu buffers / %llu streams, let go %llu / %llu; rolloff %g; headroom changes%s; "
         "levels dB direct %.1f reverb %.1f out %.1f limited %.1f",
         why, buffers, streams, mixins, d3, sources, playing, fed, (unsigned long long)g_made_buffers,
         (unsigned long long)g_made_streams, (unsigned long long)g_freed_buffers, (unsigned long long)g_freed_streams,
         g_rolloff, head.empty() ? " none" : head.c_str(), MeterDb(g_meter.direct), MeterDb(g_meter.reverb),
         MeterDb(g_meter.out), MeterDb(g_meter.limited));
}

// F7: the summary, the last sounds started with the loudest each was mixed at, then F9's sound dump (what plays now
// and the last sound events). Pressed right after hearing a sound wrong, and once on a load where it was right.
void SoundCheck() {
    static int n = 0;
    n++;
    LOGR("sound check %d ===============================================================", n);
    SoundSummary("F7");
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint64_t now = SoundMs();
        LOGR("sound check %d: the last sounds started, oldest first (peak: the loudest bin gain mixed in its first %.0f s; "
             "dry: into its submix, sub: the submix's distance attenuation, dist: metres from the listener)",
             n, kStartWatchMs / 1000.0);
        for (size_t i = 0; i < g_starts.size(); i++) {
            const StartRecord& r = g_starts[(g_start_next + i) % g_starts.size()];
            if (!r.ms) continue;
            // a sound not heard (nothing mixed, or mixed at no level) more than a block after its start: why, from
            // the voice as it is now
            std::string why;
            if (r.peak == 0 && r.dry == 0 && now - r.ms > 100) {
                auto it = g_voices.find(r.obj);
                if (it == g_voices.end()) why = " | NOT HEARD: voice gone";
                else {
                    const Voice& v = it->second;
                    why = " | NOT HEARD:";
                    if (!r.mixed) why += " never mixed";
                    if (!v.stream && !v.playing) why += " stopped";
                    if (v.paused) why += " paused";
                    if (v.sync) why += " held for sync";
                    if (v.volume <= 0.0001f) why += " volume 0";
                    if (!v.nbins) why += " no mix bins";
                    if (v.output) {
                        auto sub = g_voices.find(v.output);
                        if (sub == g_voices.end() || !sub->second.mixin) why += " submix missing";
                        else if (sub->second.paused) why += " submix paused";
                    }
                    if (v.stream && v.packets.empty()) why += " no packets";
                }
            }
            LOGR("sound check %d:   -%.1fs %08X %s%s %uch %uHz play %X+%X freq %u flags %X 3d %d mode %u data %d vol "
                 "%.2f head %.2f | mixed %u peak %.3f dry %.3f sub %.2f dist %.1f out %08X | tag %X rough %.2f%s",
                 n, (now - r.ms) / 1000.0, r.obj, r.stream ? "stream" : "buffer", r.looping ? " loop" : "", r.channels,
                 r.rate, r.play_start, r.play_len, r.freq, r.flags, r.is3d, r.mode, r.use_data, r.volume, r.headroom,
                 r.mixed, r.peak, r.dry, r.sub_att, r.dist, r.output, r.tag, r.rough, why.c_str());
        }
    }
    {  // the output's last 4 s: the blocks with the most high end (hf: RMS of sample to sample steps), each with the
       // sounds started in the 100 ms before it. Static and pops stand out as hf high for their level (hf/rms).
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint64_t now = SoundMs();
        std::vector<OutBlock> recent;
        double mean_hf = 0;
        for (const OutBlock& b : g_out)
            if (b.ms && now - b.ms <= 4000) recent.push_back(b), mean_hf += b.hf;
        if (!recent.empty()) mean_hf /= double(recent.size());
        {  // the roughest sounds started in the last 4 s by their own signal (white noise ~1.4 at 48 kHz, less resampled)
            std::vector<const StartRecord*> rough;
            for (const StartRecord& r : g_starts)
                if (r.ms && now - r.ms <= 4000 && r.mixed) rough.push_back(&r);
            std::sort(rough.begin(), rough.end(), [](const StartRecord* a, const StartRecord* b) { return a->rough > b->rough; });
            LOGR("sound check %d: the roughest sounds started in the last 4 s (their own signal, before volume):", n);
            for (size_t i = 0; i < rough.size() && i < 10; i++) {
                const StartRecord& r = *rough[i];
                LOGR("sound check %d:   rough %.2f tag %X %uch %uHz play %X+%X -%.2fs peak %.3f dry %.3f sub %.2f%s", n, r.rough,
                     r.tag, r.channels, r.rate, r.play_start, r.play_len, (now - r.ms) / 1000.0, r.peak, r.dry, r.sub_att,
                     r.stream ? " stream" : "");
            }
        }
        std::sort(recent.begin(), recent.end(), [](const OutBlock& a, const OutBlock& b) { return a.hf > b.hf; });
        LOGR("sound check %d: the output's last 4 s, %zu blocks, mean hf %.4f; the 12 with the most high end:", n,
             recent.size(), mean_hf);
        for (size_t i = 0; i < recent.size() && i < 12; i++) {
            const OutBlock& b = recent[i];
            std::string started;
            for (const StartRecord& r : g_starts)
                if (r.ms && r.ms <= b.ms && b.ms - r.ms <= 100) {
                    char t[64];
                    std::snprintf(t, sizeof t, " %08X(%X+%X %uHz)", r.obj, r.play_start, r.play_len, r.rate);
                    started += t;
                }
            LOGR("sound check %d:   -%.2fs peak %.3f rms %.4f hf %.4f (hf/rms %.2f); started just before:%s", n,
                 (now - b.ms) / 1000.0, b.peak, b.rms, b.hf, b.rms > 1e-6f ? b.hf / b.rms : 0.0f,
                 started.empty() ? " none" : started.c_str());
        }
    }
    DumpRecentSound();
    LOGR("sound check %d end ===========================================================", n);
}
}  // namespace dsound

// device

// DSOUND objects are the host's; .XTLID names linked exports that would still run console code on them
static void AuditExports() {
    static const uint32_t handled[] = {
        SYM(DirectSoundCreate), SYM(IDirectSound_Release), SYM(DirectSoundUseFullHRTF), SYM(DirectSoundUseLightHRTF),
        SYM(IDirectSound_GetSpeakerConfig), SYM(IDirectSound_GetCaps), SYM(IDirectSoundBuffer_SetMode),
        SYM(IDirectSoundBuffer_SetDopplerFactor),
        SYM(IDirectSound_SetEffectData), SYM(IDirectSound_EnableHeadphones), SYM(IDirectSound_SetMixBinHeadroom),
        SYM(IDirectSound_CommitDeferredSettings), SYM(IDirectSound_SetDopplerFactor), SYM(IDirectSound_SetRolloffFactor),
        SYM(IDirectSound_SetDistanceFactor), SYM(IDirectSound_SetVelocity), SYM(IDirectSound_SetI3DL2Listener),
        SYM(IDirectSound_SetPosition), SYM(IDirectSound_SetOrientation), SYM(IDirectSound_SynchPlayback), SYM(DirectSoundDoWork),
        SYM(IDirectSound_DownloadEffectsImage), SYM(IDirectSound_GetEffectData), SYM(IDirectSound_CommitEffectData),
        SYM(IDirectSound_GetOutputLevels), SYM(IDirectSoundBuffer_SetPlayRegion), SYM(IDirectSoundBuffer_SetAllParameters),
        SYM(IDirectSoundBuffer_SetFormat), SYM(IDirectSoundBuffer_SetOutputBuffer), SYM(IDirectSoundBuffer_SetRolloffCurve),
        SYM(IDirectSoundBuffer_StopEx), SYM(IDirectSoundBuffer_Pause), SYM(IDirectSoundBuffer_SetEG),
        SYM(XAudioDownloadEffectsImage), SYM(DirectSoundCreateBuffer), SYM(IDirectSound_CreateSoundBuffer),
        SYM(IDirectSoundBuffer_Release), SYM(IDirectSoundBuffer_Unlock), SYM(IDirectSoundBuffer_SetBufferData),
        SYM(IDirectSoundBuffer_Play), SYM(IDirectSoundBuffer_Stop), SYM(IDirectSoundBuffer_SetLoopRegion),
        SYM(IDirectSoundBuffer_GetStatus), SYM(IDirectSoundBuffer_GetCurrentPosition), SYM(IDirectSoundBuffer_SetCurrentPosition),
        SYM(IDirectSoundBuffer_Lock), SYM(IDirectSoundBuffer_SetVolume), SYM(IDirectSoundBuffer_SetFrequency),
        SYM(IDirectSoundBuffer_SetFilter), SYM(IDirectSoundBuffer_SetHeadroom), SYM(IDirectSoundBuffer_SetMixBinVolumes),
        SYM(IDirectSoundBuffer_SetMixBins), SYM(IDirectSoundBuffer_SetMaxDistance), SYM(IDirectSoundBuffer_SetMinDistance),
        SYM(IDirectSoundBuffer_SetPosition), SYM(IDirectSoundBuffer_SetVelocity), SYM(IDirectSoundBuffer_SetI3DL2Source),
        SYM(DirectSoundCreateStream), SYM(CDirectSoundStream_AddRef), SYM(CDirectSoundStream_SetFormat),
        SYM(CDirectSoundStream_Release), SYM(CDirectSoundStream_GetInfo), SYM(CDirectSoundStream_GetStatus),
        SYM(CDirectSoundStream_Process), SYM(CDirectSoundStream_Discontinuity), SYM(CDirectSoundStream_Flush),
        SYM(CDirectSoundStream_FlushEx), SYM(CDirectSoundStream_Pause), SYM(CDirectSoundStream_SetVolume),
        SYM(CDirectSoundStream_SetFrequency), SYM(CDirectSoundStream_SetFilter), SYM(CDirectSoundStream_SetHeadroom),
        SYM(CDirectSoundStream_SetMixBinVolumes), SYM(CDirectSoundStream_SetMixBins), SYM(CDirectSoundStream_SetMaxDistance),
        SYM(CDirectSoundStream_SetMinDistance), SYM(CDirectSoundStream_SetPosition), SYM(CDirectSoundStream_SetVelocity),
        SYM(CDirectSoundStream_SetI3DL2Source), SYM(IDirectSoundStream_SetEG),
        SYM(IDirectSound_CreateSoundStream), SYM(CDirectSoundStream_PauseEx), SYM(CDirectSoundStream_SetRolloffFactor),
        SYM(IDirectSoundBuffer_AddRef), SYM(IDirectSoundBuffer_GetVoiceProperties),
        SYM(IDirectSoundBuffer_Set3DVoiceData), SYM(IDirectSoundBuffer_Use3DVoiceData),
        SYM(IDirectSoundBuffer_SetPitch), SYM(IDirectSoundBuffer_SetLFO),
        SYM(CDirectSoundStream_GetVoiceProperties), SYM(CDirectSoundStream_Set3DVoiceData),
        SYM(CDirectSoundStream_Use3DVoiceData), SYM(CDirectSoundStream_SetPitch), SYM(CDirectSoundStream_SetLFO),
        SYM(CDirectSoundStream_SetOutputBuffer), SYM(IDirectSound_SetAllParameters), SYM(DirectSoundGetSampleTime)};
    std::string left;
    // the library's own section: the WMA decoder shares the export ids and touches no DSOUND object
    uint32_t lo = 0, hi = 0;
    for (auto& s : g_image->sections)
        if (SYM(DirectSoundCreate) - s.va < s.vsize) lo = s.va, hi = s.va + s.vsize;
    for (auto& s : g_image->sections)
        for (uint32_t o = 0; s.name == ".XTLID" && o + 8 <= std::min(s.vsize, s.rsize); o += 8) {
            uint32_t id = g_image->U32(s.raw + o), va = g_image->U32(s.raw + o + 4);
            auto done = [&](uint32_t f) { return std::find(std::begin(handled), std::end(handled), f) != std::end(handled); };
            // a jmp to a host version is covered by it
            if (id >> 16 != 0xB || va < lo || va >= hi || !dispatch::Find(va) || done(va) ||  // 0xB: DSOUND's library id
                (G<uint8_t>(va) == 0xE9 && done(va + 5 + R32(va + 1))))
                continue;
            char b[24];
            std::snprintf(b, sizeof b, " %05X at %08X", id, va);
            left += b;
        }
    if (!left.empty()) LOGW("dsound: exports running their original code:%s", left.c_str());
}

HLE_STDCALL(DirectSoundCreate, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    if (!g_ds) {
        AuditExports();
        g_ds = mem::AllocSystem(0x40);
        std::memset(HostPtr(g_ds), 0, 0x40);
    }
    W32(a[1], g_ds);
    return 0;
}
HLE_STDCALL(IDirectSound_Release, 1) { return 0; }
HLE_STDCALL(DirectSoundUseFullHRTF, 0) { return 0; }
// DirectSoundUseLightHRTF runs its own code: it fills the 3D function table XACT's own 3D pass calls

// the APU's 48 kHz sample counter, a 32 bit register that wraps
static uint32_t SampleTime() {
    using namespace std::chrono;
    using Samples = duration<int64_t, std::ratio<1, audio::kRate>>;
    static const steady_clock::time_point start = kernel::GuestNow();
    return uint32_t(duration_cast<Samples>(kernel::GuestNow() - start).count());
}

HLE_STDCALL(DirectSoundGetSampleTime, 0) { return SampleTime(); }

// a title reading the counter register 0xFE80200C itself (XACT's engine clock) gets a [[hook]] calling this,
// on_true past the read
bool ReadSampleTime(X86Context& ctx, uint8_t*) {
    ctx.eax = SampleTime();
    return true;
}
HLE_STDCALL(IDirectSound_GetSpeakerConfig, 2) {
    constexpr uint32_t kStereo = 0;
    constexpr uint32_t kMono = 1;                     // DSSPEAKER_MONO
    constexpr uint32_t kSurroundAc3 = 0x2 | 0x10000;  // DSSPEAKER_SURROUND | DSSPEAKER_ENABLE_AC3
    uint32_t config = kStereo;
    if (audio::IsMono()) config = kMono;
    if (audio::IsSurround()) config = kSurroundAc3;
    W32(a[1], config);
    return 0;
}
// hardware voices the library's pools start with (XDK 5659 0x1EF5D1, 0x1EF5DA)
constexpr int32_t kFree2DVoices = 192;
constexpr int32_t kFree3DVoices = 64;
// (this, DSCAPS): free 2D and 3D voices, then buffer SGEs and allocated memory, which the host does not count
HLE_STDCALL(IDirectSound_GetCaps, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    int32_t free2d = kFree2DVoices;
    int32_t free3d = kFree3DVoices;
    for (auto& [obj, v] : g_voices) {
        uint32_t channels = std::min<uint32_t>(v.channels, kMaxChannels);
        if (v.is3d) free3d--;
        else free2d -= int32_t((channels - 1) / 2 + 1);
    }
    W32(a[1], uint32_t(std::max(free2d, 0)));
    W32(a[1] + 4, uint32_t(std::max(free3d, 0)));
    W32(a[1] + 8, 0);
    W32(a[1] + 12, 0);
    return 0;
}
// (this, effect, offset, data, size, flags): writes the effect's state
HLE_STDCALL(IDirectSound_SetEffectData, 6) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t state = EffectState(a[1], a[2], a[4]);
    if (!state || !a[3]) return kInvalidCall;
    std::memcpy(HostPtr(state + a[2]), HostPtr(a[3]), a[4]);
    return 0;
}
HLE_STDCALL(IDirectSound_EnableHeadphones, 2) { return 0; }
// (this, mix bin, headroom)
HLE_STDCALL(IDirectSound_SetMixBinHeadroom, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (a[1] < kBins) g_bin_headroom[a[1]] = a[2] & 7;
    return 0;
}
// DS3D_DEFERRED (apply 1): a 3D setting waits for IDirectSound_CommitDeferredSettings, as the console applies them, all
// together. Applied at once, GR2's positions moved before their sounds did: a submix still sounding was taken far away
// (or to its next sound's place) mid sound, its level cut within one block, a pop ('sound: 3D level jump' log: att
// 0.396 -> 0.010 at the same azimuth; the F6 test: freezing the 3D levels stopped the pops; user 2026-12-01).
HLE_STDCALL(IDirectSound_CommitDeferredSettings, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_commit_seen = true;
    for (auto& [o, w] : g_voices) w.wait_commit = false;
    for (auto& [obj, f] : g_deferred_voice) {
        auto it = g_voices.find(obj);
        if (it != g_voices.end()) f(it->second);
    }
    for (auto& f : g_deferred_listener) f();
    static int told = 0;
    if (told < 4 && !g_deferred_voice.empty()) {
        told++;
        LOGR("dsound: commit: %zu voice and %zu listener settings that waited for it", g_deferred_voice.size(),
             g_deferred_listener.size());
    }
    g_deferred_voice.clear();
    g_deferred_listener.clear();
    return 0;
}
HLE_STDCALL(IDirectSound_SetDopplerFactor, 3) { return 0; }
// (this, factor, apply)
HLE_STDCALL(IDirectSound_SetRolloffFactor, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    float f = F32(a[1]);
    if (f != g_rolloff) LOGR("dsound: listener rolloff factor %g", f);
    g_rolloff = std::max(f, 0.0f);
    return 0;
}
HLE_STDCALL(IDirectSound_SetDistanceFactor, 3) {
    LOG_FIRST(4, "dsound: distance factor %g (units only: not used for loudness)", F32(a[1]));
    return 0;
}
HLE_STDCALL(IDirectSound_SetVelocity, 5) { return 0; }
// (this, DSI3DL2LISTENER, apply): room, room HF, reflections and reverb are integers
HLE_STDCALL(IDirectSound_SetI3DL2Listener, 3) {
    float p[12];
    for (int i = 0; i < 12; i++) {
        uint32_t v = R32(a[1] + i * 4);
        bool integer = i < 2 || i == 5 || i == 7;
        p[i] = integer ? float(int32_t(v)) : F32(v);
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    dsp::SetListener(p);
    return 0;
}
HLE_STDCALL(IDirectSound_SetPosition, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    float p[3] = {F32(a[1]), F32(a[2]), F32(a[3])};
    DeferListener(a[4], [p] { std::copy(p, p + 3, g_listener); });
    return 0;
}
// (this, DS3DLISTENER, apply): position at +4, front at +0x1C, top at +0x28
HLE_STDCALL(IDirectSound_SetAllParameters, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    float p[3], f[3], t[3];
    for (int i = 0; i < 3; i++) {
        p[i] = F32(R32(a[1] + 4 + i * 4));
        f[i] = F32(R32(a[1] + 0x1C + i * 4));
        t[i] = F32(R32(a[1] + 0x28 + i * 4));
    }
    DeferListener(a[2], [p, f, t] {
        std::copy(p, p + 3, g_listener);
        std::copy(f, f + 3, g_front);
        std::copy(t, t + 3, g_top);
    });
    return 0;
}
HLE_STDCALL(IDirectSound_SetOrientation, 8) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    float f[3] = {F32(a[1]), F32(a[2]), F32(a[3])}, t[3] = {F32(a[4]), F32(a[5]), F32(a[6])};
    DeferListener(a[7], [f, t] {
        std::copy(f, f + 3, g_front);
        std::copy(t, t + 3, g_top);
    });
    return 0;
}
HLE_STDCALL(DirectSoundDoWork, 0) {
    g_pumped = NowMs();
    std::vector<Done> done;
    {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        done.assign(g_done.begin(), g_done.end());
        g_done.clear();
    }
    Run(ctx, done);
    return 0;
}
// starts together every voice played or unpaused with the synch playback flag
HLE_STDCALL(IDirectSound_SynchPlayback, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    for (auto& [obj, v] : g_voices) v.sync = false;
    return 0;
}

// The descriptor keeps the image's effect list so the title finds its indices. State segments hold the image's plain
// state, which the host effects read (xdk/dsp_image.cpp); code, Y memory and scratch point at zeroed memory.
// loc: DSEFFECTIMAGELOC, the I3DL2 reverb's index first
static uint32_t EffectsDesc(const std::vector<uint8_t>& img, const char* name, uint32_t loc) {
    constexpr int kStateSegment = 1;
    XDK_REQUIRE("dsound", XDK_KEY(EffectsImage_Skip0), XDK_KEY(EffectsImage_Skip1), XDK_KEY(EffectsImage_Desc));
    auto u32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= img.size()) std::memcpy(&v, &img[o], 4); return v; };
    size_t t = XDK_EffectsImage_Desc + size_t(u32(XDK_EffectsImage_Skip0) + u32(XDK_EffectsImage_Skip1)) * 4;
    uint32_t count = std::min<uint32_t>(u32(t), 64);
    LOGI("dsound: effects image %s, %u effects", name, count);
    uint32_t desc = mem::AllocSystem(8 + std::max(count, 1u) * 32);
    W32(desc, count);
    W32(desc + 4, u32(t + 4));
    std::vector<Segment> states;
    for (uint32_t i = 0; i < count; i++) {
        size_t m = t + 8 + i * 32;
        uint32_t d = desc + 8 + i * 32;
        for (int k = 0; k < 4; k++) {
            uint32_t size = u32(m + k * 8 + 4);
            uint32_t seg = mem::AllocSystem(std::max(size, 0x40u));
            std::memset(HostPtr(seg), 0, std::max(size, 0x40u));
            uint32_t at = u32(m + k * 8);
            bool inside = at <= img.size() && size <= img.size() - at;
            if (k == kStateSegment && inside) std::memcpy(HostPtr(seg), img.data() + at, size);
            if (k == kStateSegment) states.push_back({seg, size});
            W32(d + k * 8, seg);
            W32(d + k * 8 + 4, size);
        }
    }
    int32_t reverb = loc ? int32_t(R32(loc)) : -1;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_effect_states = states;
    std::vector<uint32_t> addresses;
    for (const Segment& s : states) addresses.push_back(s.at);
    dsp::Load(img, t, addresses, reverb);
    return desc;
}

HLE_STDCALL(XAudioDownloadEffectsImage, 4) {
    std::string name = ReadCString(a[0]);
    std::vector<uint8_t> img;
    if (a[2] & 1) {
        for (auto& sec : g_image->sections)
            if (sec.name == name) img.assign(static_cast<uint8_t*>(HostPtr(sec.va)), static_cast<uint8_t*>(HostPtr(sec.va)) + sec.vsize);
    } else {
        ReadGameFile(name, img);
    }
    uint32_t desc = EffectsDesc(img, name.c_str(), a[1]);
    if (a[3]) W32(a[3], desc);
    return 0;
}

// (this, image, size, location, descriptor out): the title loaded the image itself
HLE_STDCALL(IDirectSound_DownloadEffectsImage, 5) {
    std::vector<uint8_t> img(static_cast<uint8_t*>(HostPtr(a[1])), static_cast<uint8_t*>(HostPtr(a[1])) + a[2]);
    uint32_t desc = EffectsDesc(img, "from memory", a[3]);
    if (a[4]) W32(a[4], desc);
    return 0;
}
// (this, effect, offset, data, size): reads the effect's state
HLE_STDCALL(IDirectSound_GetEffectData, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t state = EffectState(a[1], a[2], a[4]);
    if (!state || !a[3]) return kInvalidCall;
    std::memcpy(HostPtr(a[3]), HostPtr(state + a[2]), a[4]);
    return 0;
}
HLE_STDCALL(IDirectSound_CommitEffectData, 1) { return 0; }
// (this, DSOUTPUTLEVELS out, reset peaks): 16 dwords of meters, silent
HLE_STDCALL(IDirectSound_GetOutputLevels, 3) {
    if (a[1]) std::memset(HostPtr(a[1]), 0, 64);
    return 0;
}

// buffers

HLE_STDCALL(DirectSoundCreateBuffer, 2) { return NewBuffer(a[0], a[1]); }
HLE_STDCALL(IDirectSound_CreateSoundBuffer, 4) { return NewBuffer(a[1], a[2]); }

// the caller in the title of the buffer method running (its return address), for the F9 record
thread_local uint32_t t_buffer_caller = 0;
#define BUFFER(name, nargs)                                 \
    static uint32_t buf_##name(Voice& v, const Args& a);    \
    HLE_STDCALL(IDirectSoundBuffer_##name, nargs) {         \
        t_buffer_caller = R32(ctx.esp);                       \
        std::lock_guard<std::recursive_mutex> lock(g_lock); \
        Voice* v = Find(a[0]);                              \
        return v ? buf_##name(*v, a) : 0x80004005u;         \
    }                                                       \
    static uint32_t buf_##name([[maybe_unused]] Voice& v, [[maybe_unused]] const Args& a)

BUFFER(Release, 1) {
    // (buffer releases not noted: gunfire filled the record)
    if (--v.refs > 0) return uint32_t(v.refs);
    if (v.owned) mem::FreeContiguous(v.owned);
    if (v.pop_block + 1 >= g_block && !v.out_cut) AddDecay(v, 0);  // freed while sounding: its last output decays
    uint32_t obj = v.obj;
    g_voices.erase(obj);
    g_freed_buffers++;  // F7 sound check
    mem::FreeSystem(obj);
    return 0;
}
BUFFER(Unlock, 5) { return 0; }
BUFFER(SetBufferData, 3) {
    if (audio::Starting()) v.told = audio::Starting();  // the game's word for this sound (audio::SetStarting)
    if (a[1] == v.data && a[2] == v.bytes) return 0;
    // the library frees its own memory, and makes it again for a size with no data
    if (v.owned && v.owned != a[1]) {
        mem::FreeContiguous(v.owned);
        v.owned = 0;
    }
    v.data = a[1];
    if (!a[1] && a[2]) v.data = v.owned = mem::AllocContiguous(a[2], 0, 0xFFFFFFFF, 4);
    v.bytes = v.play_len = v.loop_len = a[2];
    v.play_start = v.loop_start = 0;
    v.pos = 0;
    ForgetBlocks(v);
    // NoteSound(v.obj, "buffer data: %u bytes", a[2]);
    return 0;
}
BUFFER(Play, 4) {
    if (audio::Starting()) v.told = audio::Starting();
    if (v.stopping && (a[3] & 2)) v.tail = v.stopping, v.tail_pos = v.pos;  // its stop fade goes on as a tail
    if (v.stopping) v.pos = v.stop_pos, v.stopping = 0;  // played again during its stop fade
    // played while it plays, not from the start: it goes on where it is, its levels and de-click fade not begun again
    // (begun again, the fade in dipped it to silence: a click of its own)
    bool goes_on = v.playing && !v.paused && !(a[3] & 2);
    // from the start while it sounds: the old sound fades out under the new start (cut, it clicked: 0.02-0.05 at each
    // shot of the player's automatic fire, one buffer replayed per shot; F7 pop finder, user 2026-11-30)
    if (v.playing && !v.paused && (a[3] & 2) && v.pop_block + 1 >= g_block && v.pop_last > 0.002f) {
        v.tail = kDeclick;
        v.tail_pos = v.pos;
    }
    NoteSound(v.obj, "play%s%s: %X %u ch %u Hz %u B vol %.2f%s from %08X", (a[3] & 1) ? " looping" : "",
              (a[3] & 2) ? " from start" : goes_on ? " (playing already)" : "", v.tag, v.channels, v.rate, v.bytes,
              v.volume, BinsText(v).c_str(), t_buffer_caller);
    uint32_t pop_n = v.pop_n;
    if (!goes_on) v.has_gain = false;  // a new sound does not ramp from the last one's levels
    StartRecordNew(v);  // F7 sound check
    if (goes_on) v.pop_n = pop_n;
    if (!goes_on && g_commit_seen && (v.is3d || v.output)) v.wait_commit = true, v.wait_since = SoundMs();
    if (!goes_on && v.output) {  // a new sound on its submix: the submix takes its level fresh, not ramped from the last
        // sound's (it ramped from the last place's level to its new one across the new sound's first 10 ms: its attack at
        // the old level, the pops; log: every parked-with-input jump fed by a sound 0.010 s in, user 2026-12-01)
        bool shared = false;
        for (const auto& [o, w] : g_voices)
            if (o != v.obj && w.output == v.output && !w.mixin && (w.playing || w.stopping)) shared = true;
        auto it = g_voices.find(v.output);
        if (!shared && it != g_voices.end() && it->second.mixin) it->second.has_gain = false;
    }
    if (!v.playing) v.paused = false;  // a stopped buffer's voice was let go with its pause (see Pause)
    v.playing = true;
    v.looping = a[3] & 1;
    if (a[3] & 2) v.pos = 0;
    v.sync = a[3] & 4;
    return 0;
}
BUFFER(Stop, 1) {
    NoteSound(v.obj, "stop");
    StopFaded(v);
    return 0;
}
// (this, time low, time high, flags): stops now, the release envelope is not reproduced
BUFFER(StopEx, 4) {
    StopFaded(v);
    return 0;
}
// (this, flags): 0 resumes, 1 pauses, 2 holds until IDirectSound_SynchPlayback. Only a buffer playing has a voice to
// pause: the XDK's own (CMcpxBuffer::Pause, GR2 0x4EFE02) does nothing unless the voice is playing (its status & 3 ==
// 3). Pausing every buffer, idle ones too (GR2 at a pause or a load), left the idle ones paused here, and the sound
// played on one later was never heard: the player's own gunshots missing (F7 sound check: "never mixed: paused" on
// the same sample; user, 2026-11-29)
BUFFER(Pause, 2) {
    NoteSound(v.obj, "pause %u%s (pos %u of %u)", a[1], v.playing ? "" : ", not playing: ignored", v.pos, v.play_len);  // F9: the game's pause
    if (!v.playing) return 0;
    v.paused = a[1] == 1;
    v.sync = a[1] == 2;
    return 0;
}
// envelopes are not played
BUFFER(SetEG, 2) { return 0; }
// (this, start, length) in bytes, 0 length plays to the end. The loop becomes the whole region.
BUFFER(SetPlayRegion, 3) {
    if (a[1] > v.bytes || a[2] > v.bytes - a[1]) return 0x88780032u;  // DSERR_INVALIDCALL
    v.play_start = a[1];
    v.play_len = v.loop_len = a[2] ? a[2] : v.bytes - a[1];
    v.loop_start = 0;
    v.pos = 0;
    ForgetBlocks(v);
    return 0;
}
BUFFER(SetLoopRegion, 3) {
    if (a[1] > v.play_len || a[2] > v.play_len - a[1]) return 0x88780032u;
    v.loop_start = a[1];
    v.loop_len = a[2] ? a[2] : v.play_len - a[1];
    return 0;
}
// DSBSTATUS_PLAYING 1, DSBSTATUS_PAUSED 2, DSBSTATUS_LOOPING 4. GR2 resumes a buffer after its pause menu only when
// its status says PAUSED (0x2E27A0: GetStatus, test 2, then Pause(0)): without it every buffer it paused stayed paused,
// the dialogue cut off at a pause (user, 2026-12-10)
BUFFER(GetStatus, 2) {
    W32(a[1], (v.playing ? 1u : 0u) | (v.playing && v.paused ? 2u : 0u) | (v.playing && v.looping ? 4u : 0u));
    return 0;
}
BUFFER(GetCurrentPosition, 3) {
    uint32_t p = BytesOf(v, uint32_t(v.pos));
    if (a[1]) W32(a[1], p);
    if (a[2]) W32(a[2], v.play_len ? (p + BytesOf(v, 64 * 4)) % v.play_len : 0);
    return 0;
}
BUFFER(SetCurrentPosition, 2) {
    v.pos = FramesOf(v, a[1]);
    return 0;
}
BUFFER(Lock, 8) {
    uint32_t off = a[1], n = a[2];
    if (a[7] & 1) n = v.bytes;  // DSBLOCK_ENTIREBUFFER
    if (!v.bytes) return 0x80004005u;  // E_FAIL
    off %= v.bytes;
    uint32_t first = std::min(n, v.bytes - off);
    W32(a[3], v.data + off);
    W32(a[4], first);
    if (a[5]) W32(a[5], n > first ? v.data : 0);
    if (a[6]) W32(a[6], n > first ? n - first : 0);
    return 0;
}
BUFFER(SetVolume, 2) {
    v.volume = Db(int32_t(a[1]));
    return 0;
}
BUFFER(SetFrequency, 2) {
    v.freq = a[1];
    return 0;
}

BUFFER(SetFilter, 2) { return 0; }
BUFFER(SetHeadroom, 2) {
    v.headroom = Db(-int32_t(a[1]));
    return 0;
}
BUFFER(SetMixBinVolumes, 2) {
    SetBinVolumes(v, a[1]);
    return 0;
}
BUFFER(SetMixBins, 2) {
    SetBins(v, a[1]);
    return 0;
}
BUFFER(SetMaxDistance, 3) {
    float d = F32(a[1]);
    Defer(v, a[2], [d](Voice& w) { w.max_dist = d; });
    return 0;
}
BUFFER(SetMinDistance, 3) {
    float d = F32(a[1]);
    Defer(v, a[2], [d](Voice& w) { w.min_dist = d; });
    return 0;
}
BUFFER(SetPosition, 5) {
    float p[3] = {F32(a[1]), F32(a[2]), F32(a[3])};
    Defer(v, a[4], [p](Voice& w) { std::copy(p, p + 3, w.p); });
    return 0;
}
BUFFER(SetVelocity, 5) { return 0; }
BUFFER(SetI3DL2Source, 3) {
    if (!a[1]) return 0;
    I3DL2Words words = ReadI3DL2(a[1]);
    Defer(v, a[2], [words](Voice& w) { SetI3DL2(w, words); });
    return 0;
}
// (this, DS3DMODE, apply)
BUFFER(SetMode, 3) {
    uint32_t mode = a[1];
    Defer(v, a[2], [mode](Voice& w) { w.mode = mode; });
    return 0;
}
BUFFER(SetDopplerFactor, 3) { return 0; }
// (this, DS3DBUFFER, apply): position at +4, distances at +0x34 and +0x38, mode at +0x3C
BUFFER(SetAllParameters, 3) {
    float p[3];
    for (int i = 0; i < 3; i++) p[i] = F32(R32(a[1] + 4 + i * 4));
    float lo = F32(R32(a[1] + 0x34)), hi = F32(R32(a[1] + 0x38));
    uint32_t mode = R32(a[1] + 0x3C);
    Defer(v, a[2], [p, lo, hi, mode](Voice& w) {
        std::copy(p, p + 3, w.p);
        w.min_dist = lo, w.max_dist = hi, w.mode = mode;
    });
    return 0;
}
// (this, points, count, apply)
BUFFER(SetRolloffCurve, 4) {
    v.curve.clear();
    for (uint32_t i = 0; a[1] && i < std::min<uint32_t>(a[2], 64); i++) v.curve.push_back(F32(R32(a[1] + i * 4)));
    return 0;
}
// (this, submix buffer or null): the dry sound goes to the submix, which takes the place of the voice's speaker and
// crosstalk bins; its sends and LFE stay (DropSpeakers)
BUFFER(SetOutputBuffer, 2) {
    v.output = a[1];
    return 0;
}
BUFFER(AddRef, 1) { return uint32_t(++v.refs); }
BUFFER(GetVoiceProperties, 2) {
    WriteVoiceProps(v, a[1]);
    return 0;
}
BUFFER(Set3DVoiceData, 2) {
    ReadVoiceData(v, a[1]);
    return 0;
}
BUFFER(Use3DVoiceData, 2) {
    v.use_data = a[1] != 0;
    return 0;
}
BUFFER(SetPitch, 2) {
    v.freq = PitchToFrequency(a[1]);
    return 0;
}
BUFFER(SetLFO, 2) { return 0; }  // modulation is not played, as with SetEG
BUFFER(SetFormat, 2) {
    ReadFormat(v, a[1]);
    v.freq = 0;
    ForgetBlocks(v);
    return 0;
}

// streams, the object carries the XDK's own vtable

static uint32_t NewStream(uint32_t desc, uint32_t out) {
    XDK_REQUIRE("dsound", XDK_KEY(CDirectSoundStream_Vtable), XDK_KEY(CDirectSoundStream_Vtable2),
                XDK_DATA(DSound_StreamVtable), XDK_DATA(DSound_StreamVtable2));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Start();
    uint32_t obj = mem::AllocSystem(0x80);
    std::memset(HostPtr(obj), 0, 0x80);
    W32(obj + XDK_CDirectSoundStream_Vtable, kStreamVtable);
    W32(obj + XDK_CDirectSoundStream_Vtable2, kStreamVtable2);
    Voice& v = g_voices[obj];
    g_made_streams++;  // F7 sound check
    v.obj = obj;
    v.stream = true;
    uint32_t flags = R32(desc);
    v.max_packets = std::max<uint32_t>(R32(desc + 4), 1);
    ReadFormat(v, R32(desc + 8));
    v.callback = R32(desc + 12);
    v.context = R32(desc + 16);
    SetBins(v, R32(desc + 20));
    v.is3d = flags & 0x10;  // DSBCAPS_CTRL3D
    v.mute_far = flags & 0x20000;  // DSBCAPS_MUTE3DATMAXDISTANCE
    Note3DVoices();
    v.flags = flags;
    v.headroom = DefaultHeadroom(flags);
    NoteSound(obj, "stream made: format %X, %u ch, %u Hz, %u packets", v.tag, v.channels, v.rate, v.max_packets);
    g_stream_born[obj] = SoundMs();
    W32(out, obj);
    return 0;
}

HLE_STDCALL(DirectSoundCreateStream, 2) { return NewStream(a[0], a[1]); }
HLE_STDCALL(IDirectSound_CreateSoundStream, 4) { return NewStream(a[1], a[2]); }

// Every call on a stream in its first 5 seconds goes to NoteSound (F9): the method, its arguments, the answer and the
// caller in the title (its return address), for XACT dropping a line's stream (Rendezvous; 2026-11-18)
void NoteStreamCall(const char* name, uint32_t nargs, const Args& a, uint32_t r, uint32_t caller) {
    auto born = g_stream_born.find(a[0]);
    if (born == g_stream_born.end() || SoundMs() - born->second >= 5000) return;
    uint32_t a1 = nargs > 1 ? a[1] : 0, a2 = nargs > 2 ? a[2] : 0;
    if (!std::strcmp(name, "GetStatus") && a1)
        NoteSound(a[0], "%s -> status %X from %08X", name, R32(a1), caller);
    else
        NoteSound(a[0], "%s(%X, %X) = %X from %08X", name, a1, a2, r, caller);
}

// the callers up the guest stack (frame pointer chain) for a stop or a release: who ends a line's stream
void NoteStreamStack(uint32_t obj, const char* name, uint32_t ebp) {
    auto born = g_stream_born.find(obj);
    if (born == g_stream_born.end() || SoundMs() - born->second >= 5000) return;
    std::string chain;
    char hop[12];
    for (int i = 0; i < 8 && ebp >= 0x10000 && ebp < 0xF0000000u && mem::IsCommitted(ebp) && mem::IsCommitted(ebp + 7); i++) {
        uint32_t ret = R32(ebp + 4);
        std::snprintf(hop, sizeof(hop), " %08X", ret);
        chain += hop;
        uint32_t next = R32(ebp);
        if (next <= ebp) break;
        ebp = next;
    }
    NoteSound(obj, "%s callers:%s", name, chain.c_str());
}

// the game's own return addresses on the stack (.text below 0x3BB000), past where the frame chain stops at XACT
void NoteStreamGameStack(uint32_t obj, const char* name, uint32_t esp) {
    auto born = g_stream_born.find(obj);
    if (born == g_stream_born.end() || SoundMs() - born->second >= 5000) return;
    std::string found;
    char hop[12];
    int n = 0;
    for (uint32_t i = 0; i < 256 && n < 8; i++) {
        // no further than mapped memory: the stack's top (reading past it crashed at start; 2026-11-18)
        if (!mem::IsCommitted(esp + 4 * i)) break;
        uint32_t v = R32(esp + 4 * i);
        if (v < 0x11000 || v >= 0x3BB000) continue;
        std::snprintf(hop, sizeof(hop), " %08X", v);
        found += hop;
        n++;
    }
    NoteSound(obj, "%s game stack:%s", name, found.c_str());
}
#define STREAM(name, nargs)                                     \
    static uint32_t str_##name(Voice& v, const Args& a);        \
    HLE_STDCALL(CDirectSoundStream_##name, nargs) {             \
        uint32_t r;                                             \
        std::vector<Done> flushed;                              \
        {                                                       \
            std::lock_guard<std::recursive_mutex> lock(g_lock); \
            Voice* v = Find(a[0]);                              \
            r = v ? str_##name(*v, a) : 0x80004005u;            \
            NoteStreamCall(#name, nargs, a, r, R32(ctx.esp));   \
            if (!std::strcmp(#name, "FlushEx") || !std::strcmp(#name, "Release") || !std::strcmp(#name, "Flush")) \
                NoteStreamStack(a[0], #name, ctx.ebp),          \
                    NoteStreamGameStack(a[0], #name, ctx.esp);  \
            flushed.swap(t_flushed);                            \
        }                                                       \
        Run(ctx, flushed);                                      \
        return r;                                               \
    }                                                           \
    static uint32_t str_##name([[maybe_unused]] Voice& v, [[maybe_unused]] const Args& a)

// the stream's callbacks still queued and those of its flushed packets, in order, go to the calling thread; an
// asynchronous flush (FlushEx DSSTREAMFLUSHEX_ASYNC) leaves them to come later, as the console does. XACT stops a
// cue that way and only marks the cue stopping after the call: callbacks run inside it saw packets come back to a
// playing cue and queued the rest of the line, so skipped dialogue played on over the next.
static void FlushStream(Voice& v, bool async = false) {
    for (auto& pk : v.packets) Complete(v, pk, kFlushed);
    v.packets.clear();
    v.pos = 0;
    for (auto it = g_done.begin(); !async && it != g_done.end();) {
        if (it->voice != v.obj) {
            ++it;
            continue;
        }
        t_flushed.push_back(*it);
        it = g_done.erase(it);
    }
    constexpr uint64_t kStopMs = 50;
    if (v.active || v.on) v.stopping_until = SoundMs() + kStopMs;  // stopping_until: Voice
    Deactivate(v);
}

STREAM(AddRef, 1) { return uint32_t(++v.refs); }
STREAM(SetFormat, 2) {
    v.flushing = false;
    FlushStream(v);
    ReadFormat(v, a[1]);
    v.freq = 0;  // the XDK sets the pitch back to the new format's own rate
    ForgetBlocks(v);
    NoteSound(v.obj, "stream format: %X, %u ch, %u Hz", v.tag, v.channels, v.rate);
    return 0;
}
STREAM(Release, 1) {
    if (--v.refs > 0) return uint32_t(v.refs);
    NoteSound(v.obj, "stream released (%u packets left)", uint32_t(v.packets.size()));
    FlushStream(v);
    if (v.pop_block + 1 >= g_block && !v.out_cut) AddDecay(v, 0);  // freed while sounding: its last output decays
    uint32_t obj = v.obj;
    g_voices.erase(obj);
    g_freed_streams++;  // F7 sound check
    mem::FreeSystem(obj);
    return 0;
}
STREAM(GetInfo, 2) {
    uint32_t info = a[1];
    W32(info, 0x3);  // fixed sample size, fixed packet alignment
    W32(info + 4, v.tag == 0x69 ? 36u * v.channels : v.align);
    W32(info + 8, 0);
    W32(info + 12, 0);
    return 0;
}
// DSSTREAMSTATUS: READY 1 (takes a packet), PLAYING 0x10000 (the voice is on), PAUSED 0x20000, STARVED 0x40000 (on,
// no packets left). XACT ends a streamed cue once PLAYING drops, and checks it before its first packet goes in.
STREAM(GetStatus, 2) {
    uint32_t s = v.packets.size() < v.max_packets ? 1u : 0u;
    if (v.active || v.on) {
        s |= 0x10000;
        if (v.paused) s |= 0x20000;
        if (v.packets.empty()) s |= 0x40000;
    } else if (v.stopping_until && SoundMs() < v.stopping_until) {
        s |= 0x10000 | 0x40000;  // flushed while playing, still stopping (stopping_until)
    }
    W32(a[1], s);
    return 0;
}
STREAM(Process, 3) {
    if (audio::Starting()) v.told = audio::Starting();
    uint32_t in = a[1];
    if (!in) return 0;
    Packet pk{R32(in), R32(in + 4), R32(in + 8), R32(in + 12), R32(in + 16)};
    NoteSound(v.obj, "stream packet%s: %X %u Hz vol %.2f%s", v.flushing ? " while flushing (dropped)" : "", v.tag,
              v.freq ? v.freq : v.rate, v.volume, BinsText(v).c_str());
    if (pk.completed_ptr) W32(pk.completed_ptr, 0);
    if (v.flushing) {  // comes back flushed, its callback later from the queue
        Complete(v, pk, kFlushed);
        return 0;
    }
    if (pk.status_ptr) W32(pk.status_ptr, kPacketPending);
    if (v.tag == 0x69 && pk.size % (36u * std::max<uint32_t>(v.channels, 1))) {  // a packet ending mid ADPCM block
        static int told = 0;
        if (told++ < 20)
            LOGR("dsound: stream %08X packet of %u bytes is not whole ADPCM blocks (%u ch, %u Hz): the next one starts "
                 "mid block",
                 v.obj, pk.size, v.channels, v.rate);
    }
    v.stopping_until = 0;  // playing again: its real state
    v.packets.push_back(pk);
    if (!v.active) StartRecordNew(v);  // F7 sound check
    if (!v.active) v.has_gain = false;  // after going quiet a stream starts its levels fresh
    v.active = true;
    v.ending = false;
    return 0;
}
static bool LinksXact();  // below
STREAM(Discontinuity, 1) {
    NoteSound(v.obj, "stream discontinuity (%u packets queued%s)", uint32_t(v.packets.size()), v.on && !v.active ? ", started, never fed" : "");
    if (!v.packets.empty()) v.ending = true;
    // started by Pause but never fed: without XACT it stops too (GR2 waited on it for ever, 0x2E3710)
    else if (v.active || (v.on && !LinksXact())) FlushStream(v);
    return 0;
}
STREAM(Flush, 1) {
    NoteSound(v.obj, "stream flush (%u packets queued)", uint32_t(v.packets.size()));
    v.flushing = false;
    FlushStream(v);
    return 0;
}
// (this, time low, time high, flags): 1 DSSTREAMFLUSHEX_ASYNC, 2 and 4 the release envelopes (not played)
// An asynchronous one also flushes what comes in while it runs: XACT stops a cue with it while its reads for that
// cue are still landing, and only stops reading once packets come back flushed. Played, they ran the line on.
STREAM(FlushEx, 4) {
    if (a[3] & 1) v.flushing = true;
    else v.flushing = false;
    NoteSound(v.obj, "stream flush ex %X (%u packets queued)", a[3], uint32_t(v.packets.size()));
    if (a[3] && !v.active && (!v.on || LinksXact())) return 0;
    FlushStream(v, a[3] & 1);
    return 0;
}
// DSSTREAMPAUSE: 0 resume, 1 pause, 2 synch pause (held for SynchPlayback), 3 pause without starting the voice.
// The first three start the voice, so the stream reports PLAYING even before its first packet.
// the title links XACT (XACTENG): its streamed cues count on a stream set up with Pause reporting PLAYING
static bool LinksXact() {
    static const bool xact = [] {
        for (auto& l : g_image->libraries)
            if (l.name == "XACTENG") return true;
        return false;
    }();
    return xact;
}

static void SetStreamPause(Voice& v, uint32_t mode) {
    NoteSound(v.obj, "stream pause %u (%u packets queued)", mode, uint32_t(v.packets.size()));
    v.flushing = false;  // XACT sets a stream up for its next cue with Pause
    v.stopping_until = 0;
    v.paused = mode == 1 || mode == 3;
    v.sync = mode == 2;
    // Without XACT, pausing an idle stream (no packets, never started) does not start its voice: Ghost Recon 2 makes
    // its music streams paused, then waits for PLAYING to drop before the next track (0x2E3710), forever otherwise.
    if (mode == 1 && !v.active && v.packets.empty() && !LinksXact()) return;
    if (mode != 3) v.on = true;
}
STREAM(Pause, 2) {
    SetStreamPause(v, a[1]);
    return 0;
}
// (this, time low, time high, flags): takes effect now, the timestamp is not honored
STREAM(PauseEx, 4) {
    SetStreamPause(v, a[3]);
    return 0;
}
STREAM(SetVolume, 2) {
    v.volume = Db(int32_t(a[1]));
    return 0;
}
STREAM(SetFrequency, 2) {
    v.freq = a[1];
    return 0;
}
STREAM(SetFilter, 2) { return 0; }
// (this, submix buffer or null): as the buffer's
STREAM(SetOutputBuffer, 2) {
    v.output = a[1];
    return 0;
}
STREAM(GetVoiceProperties, 2) {
    WriteVoiceProps(v, a[1]);
    return 0;
}
STREAM(Set3DVoiceData, 2) {
    ReadVoiceData(v, a[1]);
    return 0;
}
STREAM(Use3DVoiceData, 2) {
    v.use_data = a[1] != 0;
    return 0;
}
STREAM(SetPitch, 2) {
    v.freq = PitchToFrequency(a[1]);
    return 0;
}
STREAM(SetLFO, 2) { return 0; }  // modulation is not played, as with SetEG
// the library's own writes voice registers a host stream does not have; envelopes are not played
HLE_STDCALL(IDirectSoundStream_SetEG, 2) { return 0; }
STREAM(SetHeadroom, 2) {
    v.headroom = Db(-int32_t(a[1]));
    return 0;
}
STREAM(SetMixBinVolumes, 2) {
    SetBinVolumes(v, a[1]);
    return 0;
}
STREAM(SetMixBins, 2) {
    SetBins(v, a[1]);
    return 0;
}
STREAM(SetMaxDistance, 3) {
    v.max_dist = F32(a[1]);
    return 0;
}
STREAM(SetMinDistance, 3) {
    v.min_dist = F32(a[1]);
    return 0;
}
STREAM(SetPosition, 5) {
    for (int i = 0; i < 3; i++) v.p[i] = F32(a[1 + i]);
    return 0;
}
STREAM(SetVelocity, 5) { return 0; }
// (this, factor, apply): the stream's own rolloff factor
STREAM(SetRolloffFactor, 3) {
    LOG_FIRST(8, "dsound: stream rolloff factor %g", F32(a[1]));
    v.rolloff = std::max(F32(a[1]), 0.0f);
    return 0;
}
STREAM(SetI3DL2Source, 3) {
    if (!a[1]) return 0;
    I3DL2Words words = ReadI3DL2(a[1]);
    Defer(v, a[2], [words](Voice& w) { SetI3DL2(w, words); });
    return 0;
}

// a line from outside (the game's XACT trace, src\game\xact_trace.cpp) into the F9 sound record
namespace dsound {
void NoteText(uint32_t obj, const char* text) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    NoteSound(obj, "%s", text);
}
}  // namespace dsound
