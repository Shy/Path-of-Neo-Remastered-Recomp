#pragma once
// LOCAL (PON) agent/music: one track of the player's own, mixed into the game's output (48 kHz, front left and right).
#include <cstdint>
#include <filesystem>

namespace audio::custom {

// decodes file (wav, mp3, flac, or ogg where Windows can) on a thread of its own; a second call with the same file does nothing
void Load(const std::filesystem::path& file);
// from from_s of the track; at its end it goes back to from_s. Each call after a Stop starts there again
// at_s > from_s: carry on from there (the loop still goes back to from_s)
void Play(float fade_in_s, double from_s = 0, double at_s = 0);
double Position();                 // where the track is, in seconds
void Stop(float fade_out_s);
void SetGain(float gain);          // the level to play at (the game's music volume); ramps
void SetPaused(bool paused);
float Envelope();                  // 0 silent .. 1 fully in, for fading the game's own music the other way
bool Playing();                    // started and not yet faded out

// output thread: adds the track to interleaved frames of audio::kChannels
void Mix(float* out, uint32_t frames);

}  // namespace audio::custom
