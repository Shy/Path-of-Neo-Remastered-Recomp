# Path of Neo Remastered

An **unofficial** native PC port (static recompilation, Direct3D 12) of the original Xbox game *The Matrix: Path of Neo*.
It is a fan project, not affiliated with or endorsed by the game's owners.

**No game files are included.** You need your own original Xbox disc of the game, North American (USA) release,
as a `.iso` image made from that disc. The PAL, PS2, GameCube and PC versions do not work.

## Play

1. Download `PathOfNeoRemastered-v1.0.0-Windows-x64.zip` from the [releases page](https://github.com/TheRealAfsan/Path-of-Neo-Recomp/releases)
   and extract it to a folder you can write to (not Program Files).
2. Run `PathOfNeoRemastered.exe`, choose **Load game file** and pick your `.iso`.
3. Press **Play**. The first start prepares the game's code on your PC. This happens once.

Needs Windows 10 or 11 (64-bit) and a Direct3D 12 graphics card. DLSS and Reflex need an NVIDIA RTX card; other cards use FSR.
The programs are not code-signed, so Windows SmartScreen may warn you.

**Online co-op is pre-alpha**: expect problems. Both PCs need the same download and their own copy of the game.

## HD texture pack (optional)

<https://github.com/TheRealAfsan/Path-of-Neo-HD-Pack/releases/tag/hd-pack-v1> (unzip into the game folder).

## Build from source

Needs Windows, Visual Studio 2022 Build Tools (C++ and Windows SDK), LLVM/clang, CMake 3.25+, Ninja and an internet
connection for the libraries CMake downloads. Put your own game's files (with `default.xbe`) in `game/assets`, then in an
"x64 Native Tools" prompt:

    cd game
    cmake --preset release
    cmake --build out/build/release

Optional: put the NVIDIA Streamline SDK in `deps/streamline` (DLSS, Reflex) and the AMD FidelityFX SDK in `deps/fidelityfx`
(FSR). `python scripts/package_release.py` makes a release folder and needs both.

`lobby/` is the Cloudflare Worker used to find online rooms.

## Licences

Built on [XboxXBE-Recomp](https://github.com/TGP482/XboxXBE-Recomp) (MIT, `game/sdk/LICENSE`). Third-party software and fonts:
`THIRD_PARTY_NOTICES.txt`. This repository does not grant a licence for the rest of the code.
