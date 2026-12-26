#pragma once
// LOCAL (PON) agent/cutcomposite: HD films. hd_movies\<film>.mp4 beside the exe (PON_HD_MOVIES_DIR=folder for tests) replaces the
// PICTURE of the film <film>.sfd. The game plays its own film as ever: clock, sound, skipping and fades are untouched. Picture n of
// the file is picture n of the disc's film; it is drawn in place of the disc's texture that holds picture n (gpu/d3d12.cpp HdFilm).
// Without a file, or when a picture is late, the disc's picture is drawn. settings.toml hd_movies (backend.h g_hd_movies).
#include <cstdint>
#include <string>
#include <vector>

namespace gpu::filmhd {

// the game opens a film file (kernel/files.cpp)
void Open(const std::string& path);
// CRI hands out picture n of the running film (src/game/films.cpp)
void Got(uint32_t n);
// the last picture handed out now lies in the texture at physical address data
void Wrote(uint32_t data);

// the HD picture that belongs to the texture at data: an id that no other picture of the run has, 0 = none (no file, or switched off)
uint64_t PictureAt(uint32_t data);
// its pixels, B8G8R8A8 rows of width * 4, if they are decoded; the caller's old buffer is taken back for the next picture
bool Take(uint64_t id, std::vector<uint8_t>& px, uint32_t& width, uint32_t& height);
// for the line in the log at a film's end
void Drawn(bool hd);

}  // namespace gpu::filmhd
