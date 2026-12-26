// LOCAL (ETM): the launcher's music, see launcher_music.cpp
#pragma once
#include <string>

namespace app::launcher {
bool HaveMusic();          // LOCAL (PON): a track is in launcher_music\ (and PON_LAUNCHER_MUSIC is not 0)
void SetMusicFile(const std::string& f);  // LOCAL (PON): launcher_music_file
void SetMusicVolume(float v);             // LOCAL (PON): the master volume, 0..1
void StartMusic(bool on);  // on false: loaded, but silent until MusicOn(true)
void MusicOn(bool on);     // fades in or out
void StopMusic();          // fades out, then returns (under half a second)
}  // namespace app::launcher
