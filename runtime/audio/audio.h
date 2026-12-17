#pragma once
#include <cstdint>
#include <functional>

namespace audio {

constexpr uint32_t kRate = 48000;
// the console's speaker bins: front left, front right, centre, sub, back left, back right
constexpr uint32_t kChannels = 6;

// starts the platform output, which pulls interleaved float frames of kChannels from render.
// Returns once the device is open and IsSurround is known.
void StartOutput(std::function<void(float* out, uint32_t frames)> render);

// the mix is 5.1: by the audio output setting, or on automatic when the default device has 5.1 speakers
bool IsSurround();
// the audio output setting is mono: the stereo mix plays as one channel on the front pair
bool IsMono();

// audio output setting, any thread; a change applies at once
constexpr uint32_t kOutputAuto = 0;
constexpr uint32_t kOutputStereo = 1;
constexpr uint32_t kOutputSurround = 2;
constexpr uint32_t kOutputMono = 3;
void SetOutputMode(uint32_t mode);

// a focus pause (app/focus_pause.cpp): the output stops where it is and nothing is mixed until it is let go
void SetPaused(bool paused);

}  // namespace audio

// Sound categories, for the game's own volume sliders (GameInfo::sound_category and sound_level): the files a game
// reads its sounds from say what they are (its wave banks: voices, music, effects), and each playing voice takes the
// category of the memory its data was read into (categories.cpp)
namespace audio {

enum SoundCategory : int {
    kSoundOther = 0,  // not read from a sound file the game named: plays as the title set it
    kSoundEffects,    // effects: guns, explosions, impacts
    kSoundAmbient,    // background ambience
    kSoundVoice,      // speech
    kSoundMusic,
    kSoundReverb,     // the title's I3DL2 reverb (a level only: no voice has it)
    kSoundCategories,
};
const char* SoundCategoryName(int category);

// a read of a file into guest memory (kernel files.cpp): its range now holds that file's data, of the game's category
// for the file (GameInfo::sound_category), or of none
void NoteRead(const char* xbox_path, uint32_t addr, uint32_t len);
// the category of the sound data at addr (kSoundOther when unknown)
int SoundDataCategory(uint32_t addr);
// a category's level, 1 as the title set it (GameInfo::sound_level)
float SoundLevel(int category);
// a game sorts its sounds: reads are noted only then
bool SortsSounds();
// a game whose sound engine plays from memory of its own (not where the file was read to: Rainbow Six 3) says what it
// is starting: while set (on this thread), a buffer given its data or played, or a stream fed, takes this category
// (0 again: none). Ahead of the file's category
void SetStarting(int category);
int Starting();

}  // namespace audio
