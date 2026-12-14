# License of this repository

This repository started as a copy of [SoundFlow](https://github.com/LSXPrime/SoundFlow) (upstream commit `0a1f2c9`) 
and has gone its own way for the MusicWaffle music player. It is not kept in sync with upstream.

- Everything that came from SoundFlow keeps its original MIT license and copyright notice (`LICENSE.upstream.md`).
- Changes made here, from `0a1f2c9` on (`git log 0a1f2c9..` lists them), are licensed under 
  the GNU Affero General Public License version 3 (`LICENSE.md`), the same license as MusicWaffle.
- A file that holds both, such as the rewritten `Native/ffmpeg-codec/soundflow-ffmpeg.c`, is MIT for the original lines and AGPL-3.0 for the changed ones. 
  Using it means keeping the MIT notice and following the AGPL terms.
- Libraries built into the native codec library keep their own licenses, see `SOUNDFLOW-THIRD-PARTY-NOTICES.txt`.
