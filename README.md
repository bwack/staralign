# staralign

Lines up video with separately recorded audio.

You record with a camera and, at the same time, with an audio recorder such as a
Zoom H1n. staralign listens to both, finds where each video belongs in each
recording, and then either

- creates new videos with the recorder sound in place of the camera sound, or
- writes a timeline of your original files that you can **open in Kdenlive**.

One long recording can cover many videos, and one video can span several
recordings (the recorder was stopped and restarted). Where no recorder was
running, the camera sound is kept. Your original files are never modified.

![A camera and an audio recorder make files, their sounds are matched as star patterns, and the recorder audio ends up lined up under the videos](docs/intro.svg)


## Requirements

`ffmpeg` and `ffprobe` must be on your `PATH`, on both Linux and Windows.

On Windows, install ffmpeg (which includes `ffprobe`) from a terminal with
winget:

```powershell
winget install Gyan.FFmpeg
```

Or download a build from [gyan.dev](https://www.gyan.dev/ffmpeg/builds/), unzip
it, and add its `bin` folder to your `PATH`. Either way, open a new terminal
afterwards and check that both are found:

```powershell
ffmpeg -version
ffprobe -version
```

To build on Linux (or WSL) you need `gcc` and `make`. On Ubuntu:

```sh
sudo apt install gcc make ffmpeg
```

## Download

Ready-made files are on the
[releases page](https://github.com/bwack/staralign/releases). ffmpeg is still
needed, see above.

- **Windows:** run `staralign-<version>-windows-setup.exe`. It is not signed, so
  Windows SmartScreen may warn you; choose **More info**, then **Run anyway**.
- **Linux (x86-64):**

  ```sh
  tar xzf staralign-<version>-linux-x86_64.tar.gz
  install -D staralign-<version>-linux-x86_64/staralign ~/.local/bin/staralign
  ```

## Build

```sh
make          # Linux program: ./staralign
make test     # run it on generated test footage
```

The Linux build uses `-march=native`, so build it on the machine that runs it.

### Install on Linux

```sh
make install      # copies staralign to ~/.local/bin
make uninstall
```

To install somewhere else, set `PREFIX`, for example
`sudo make install PREFIX=/usr/local`. If `staralign` is not found afterwards, add
`~/.local/bin` to your `PATH`.

### Windows

The Windows program and installer are cross-built from Linux:

```sh
sudo apt install gcc-mingw-w64-x86-64 nsis
make windows     # staralign.exe
make installer   # staralign-setup.exe
make all         # Linux program, staralign.exe and the installer
```

The installer installs for the current user and adds `staralign` to `PATH`. It does
not include ffmpeg; see [Requirements](#requirements). Open a new terminal after
installing.

## Use

### Interactive

Run `staralign` with no folder, inside the folder with your files:

```sh
cd my-shoot
staralign
```

It shows the timeline in the terminal, with video and audio tracks and a list of
files.

![The interactive view: a list of files above a video track, an audio track and a time ruler](docs/terminal.svg)

| Key          | Action                                   |
|--------------|------------------------------------------|
| Up / Down    | select a file                            |
| Space        | tick or untick it                        |
| `u` / `d`    | move a video up or down a track          |
| `a`          | put it back on its automatic track       |
| `+` / `-`    | zoom                                     |
| Left / Right | scroll                                   |
| `c`          | keep or cut the camera sound             |
| `w`          | write the `.otio` timeline               |
| `q`          | quit                                     |

The longest videos go on V1, and overlapping ones go above. In Kdenlive the
upper track covers the lower, so use `u` and `d` to choose what is on top, for
example to put a screen recording on V1 under a shot of the speaker. A moved
clip stays put and automatic clips make room. If two overlapping clips are moved
to the same track, the latest move wins. The choice is not saved after you quit.

Start with `staralign -R` to include subfolders. Their files are listed with the
folder name, such as `dir1/a.mp4`.

The list keeps files that match each other together, marked with a bracket, and
follows their order on the timeline.

With no audio files in the folder, the videos are lined up with each other by
their sound instead, for example two cameras filming the same thing. This works
in the interactive view and with `-t`.

All files start ticked. If the folder holds a finished render of the same shoot,
untick it or move it to a subfolder, or it will show up as an extra clip.

### Command line

```sh
staralign my-shoot                          # report matches, write nothing
staralign --write -o synced my-shoot        # new videos with the recorder sound
staralign -t my-shoot.otio my-shoot         # timeline for Kdenlive
staralign videos/ recordings/               # video and audio in separate folders
```

| Option                    | Meaning                                               |
|---------------------------|-------------------------------------------------------|
| `-R`, `--recursive`       | also search subfolders                                |
| `-w`, `--write`           | create new videos with the recorder sound             |
| `-o`, `--output DIR`      | where to put them (default `./synced`)                |
| `--mkv`                   | MKV with FLAC audio (default is MOV with PCM audio)   |
| `-t`, `--timeline FILE`   | write an `.otio` timeline of the original files       |
| `--fps N`                 | frame rate of the timeline (default 30)               |
| `--keep-camera-sound`     | keep camera sound in the timeline under the recorder  |
| `-c`, `--min-confidence N`| percent of windows that must agree (default 40)       |
| `-s`, `--stars`           | draw the matching constellations                      |
| `-h`, `--help`            | show help                                             |

File types:

- Video: `mp4`, `mov`, `mkv`, `avi`, `m4v`, `mts`
- Audio: `wav`, `mp3`, `flac`, `m4a`, `aac`, `ogg`

## What you get

**New videos** (`--write`) are named `<name>_synced.mov`. The picture is copied
without re-encoding. Clock drift between camera and recorder is corrected when it
would exceed 10 ms over the clip. Existing files are not overwritten.

**Timelines** (`-t`) refer to your original files, so nothing is re-encoded or
copied. To import one into an open project in Kdenlive (tested with 25.12.1):

1. Select the sequence you want to import to. Use a new, empty one: **the import
   overwrites what is in the selected sequence**.
2. Import the `.otio` file (**File → OpenTimelineIO Import**).
3. Press **Cancel** on the warning dialog that comes up.

The timeline arrives in the selected sequence (`timeline1` in the picture below).

- Takes that no recording links together are placed in the order of the date and
  time in their file names (`20260131_142500` or `2026-01-31 14-25-00`).
- Unmatched clips are placed by file name time too.
- Stretches without any video are removed.
- Clock drift is **not** corrected in timelines.
- Clips are placed on whole frames, so they can be off by about half a frame.

![A staralign timeline imported in Kdenlive: the video on V1, and on A1 the first recording, the camera sound where no recorder ran, then the second recording](docs/kdenlive-imported.png)

## How it works

The idea is the same as in song recognition. The loudest points in the
spectrogram of a sound form a pattern like stars, which survives noise, distance
and a cheap camera microphone. Pairs of nearby stars are looked up between the
camera sound and the recordings, and the matches vote for where the video starts.
The answer is then fine-tuned on the waveforms.

![The steps of the matching algorithm](docs/algorithm.png)

Sound is decoded to 8 kHz mono in memory for the analysis, about 115 MB per hour
of audio or video. No temporary audio files are written.

## License

[MIT](LICENSE)
