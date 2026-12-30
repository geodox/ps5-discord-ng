# Dependencies

The source code in this repository is under the [MIT License](LICENSE). The released `ps5-discord-ng.elf` includes GPLv3+ code from the PS5 Payload SDK, so the binary is distributed under the [GNU GPL v3](licenses/GPL-3.0.txt).

License texts for the libraries are in [THIRD_PARTY_LICENSES.txt](THIRD_PARTY_LICENSES.txt).

## Libraries linked into `ps5-discord-ng.elf`

[`probes/build_dave_test.sh`](probes/build_dave_test.sh) downloads and builds these at the exact versions below.

| Library | Version | License | Used for |
|---|---|---|---|
| [libdave](https://github.com/discord/libdave) | 1.3.0 (`b5463c4`) | MIT | End-to-end encryption (DAVE) for Go Live |
| [mlspp](https://github.com/cisco/mlspp) | `1cc50a1` (the version libdave asks for) | BSD-2-Clause | MLS key exchange for libdave |
| [BoringSSL](https://github.com/google/boringssl) | `e9c7cc6` | Apache-2.0 | TLS and encryption |
| [nlohmann/json](https://github.com/nlohmann/json) | `3220638` | MIT | JSON parsing |
| [Opus](https://github.com/xiph/opus) | 1.5.2 (`ddbe483`) | BSD-3-Clause | Converting audio attachments, and backup audio encoder when the PS5's own is unavailable |
| [dr_libs](https://github.com/mackron/dr_libs) | `dfbebc3` | MIT No Attribution | Playing MP3, WAV and FLAC files from chat |
| [stb_vorbis](https://github.com/nothings/stb) | 1.25 (`2186693`) | MIT | Playing Ogg Vorbis files from chat |
| [vo-aacenc](https://github.com/mstorsjo/vo-aacenc) | `a277487` | Apache-2.0 | Sound of the streams you watch |

The script makes two small source changes: BoringSSL gets its random bytes from `arc4random_buf` instead of `getentropy`, and two mlspp libraries this project doesn't use are left out of the build.

To change a version, update it here and in the script, then delete that library's `.a` files from `~/dave-ps5-test/prefix/lib` so it gets rebuilt.

## PS5 Payload SDK

| Dependency | Version | License |
|---|---|---|
| [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) | `dfcd88c` or newer | GPL-3.0-or-later, except where a file says otherwise |

The SDK's startup code and its LLVM C++ runtime (libc++, libc++abi, libunwind) are linked into the ELF.

SDK release v0.50 is too old: support for 14.23, 14.40 and 14.42 was added after it. Until a newer release is out, build the SDK from source.

## Build tools

These are not included in the ELF. Other recent versions should work too.

| Tool | Tested version |
|---|---|
| `clang`, `ld.lld` and LLVM tools | 21.1.8 |
| CMake | 4.2.3 |
| `bash`, `git`, `make`, `python3`, binutils | Any recent version |

Rebuilding the Hermes deltas also needs Node.js. Normal builds don't.
