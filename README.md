# Golden Ear

Golden Ear is a native Windows application for blind listening tests. Use ABX or Identify Hi-Fi to compare lossless tracks with MP3, AAC, LDAC, aptX HD, or SBC. Use Hearing Range to test which frequencies you can detect on your current audio setup. [Product requirements](PRD.md)

## Screenshots

**ABX in light mode.** Compare A, B, and X, loop a section of the track, and review the answer alongside the session scores.

![Light-mode ABX session with a waveform loop, the revealed sample identities, and scores by bitrate](assets/screenshots/abx-light.png)

**Identify Hi-Fi in dark mode.** Listen to A and B and choose which sample is lossless.

![Dark-mode Identify Hi-Fi session with two sample cards, playback controls, and the answer buttons](assets/screenshots/identify-hi-fi-dark.png)

**Hearing Range in dark mode.** Play a trial, count the beeps, and review results by frequency.

![Dark-mode Hearing Range trial at 1 kHz with beep-count controls and a results table by frequency](assets/screenshots/hearing-range-dark.png)

## Download for Windows

Choose a Windows AMD64 ZIP, extract the entire archive, and run `golden-ear.exe`. Both ZIPs include the bundled tracks. [GitHub Releases](https://github.com/xudon9/GoldenEar/releases)

- **With FFmpeg** includes FFmpeg with LAME for codec tests. The release includes the dependency sources and build script as a separate download.
- **Without FFmpeg** uses an existing `ffmpeg.exe` on PATH for codec tests. You can also select its location under **Preferences → Audio → Browse for FFmpeg**.

## Build and run

Use Windows C11 and C++20 compilers and CMake. Codec tests use an FFmpeg build that includes `libmp3lame`, AAC, aptX HD, and SBC. A path selected under **Preferences → Audio** takes priority. Automatic discovery checks the `GOLDEN_EAR_FFMPEG` override, a bundled copy next to the app, and PATH. Golden Ear builds the LDAC encoder and decoder from the included sources. [FFmpeg encoder documentation](https://ffmpeg.org/ffmpeg-codecs.html) · [LDAC sources and licenses](third_party/ldac/README.md)

From the repository root, configure and build with Visual Studio and the Desktop development with C++ workload.

```powershell
cmake -S . -B build
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
.\build\Release\golden-ear.exe
```

With MinGW, configure using `cmake -S . -B build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release`. The executable is `build\golden-ear.exe`. If FFmpeg is on `PATH` at configure time, CTest also runs encode/decode and alignment checks for every preset.

The build copies the bundled tracks and their credits to `tracks` and the LDAC license and notice files to `licenses` next to `golden-ear.exe`. Keep those folders with the executable when distributing it.

## Run a test

1. **Home** shows the **Test track**. Use **Choose track** to pick another track from the **Library**, or **Import tracks** to add your own. When you import several files, the first newly added track becomes the test track. In the **Library**, clear **Show bundled tracks** to use only your imports. The app saves bundled-track visibility, your imported paths, and your test settings in `%LOCALAPPDATA%\GoldenEar\settings.txt`. `GOLDEN_EAR_HOME` overrides that directory.
2. Choose a test type, select a codec from the **Compression codec** dropdown, and enable one or more of its bitrate presets. Open **Advanced options** at the bottom of setup to switch from **Ladder** to **Random** or adjust **Trials per level**. Ladder advances after the configured number of answers at each bitrate (12 by default) and finishes after the final answer at the highest enabled bitrate. Only submitted answers count toward the preset.
3. Start a session on **Home**. Use the play icon below the waveform to begin and the A, B or X buttons to switch while listening. The curved arrows jump backward or forward five seconds. Submit an answer using the separate A/B answer buttons. The sample cards then show the quality of A and B and, in ABX, which side matches X. Above the track title, **Choose track** opens the **Library** and **Random track** picks a different track immediately. Before an answer, either action replaces the trial at the same quality. After an answer, it opens the next trial on the new track. **Skip** discards the unanswered trial.
4. **Back to setup** ends the current test and keeps its results on **Home** while you choose a new test type. **Finish and restart** starts a fresh session with the same settings and resets the results. To hide the restart action, turn off **Restart after finishing** in **Preferences → Session**. Results show per-profile accuracy and an anytime-valid p-value adjusted across the enabled profiles.

By default, the current track plays until you choose another one. Turn on **Shuffle tracks** in **Preferences → Session** to select a different track after the first trial when several are available.

Consecutive trials with the same track, codec, and bitrate reuse the decoded audio in memory. Golden Ear caches up to 128 MiB of compressed audio by default, evicting the least recently used entries. Change the limit in **Preferences → Session → Audio cache limit**. Lowering the limit frees space immediately, and setting it to 0 disables caching and background encoding. With caching enabled, Golden Ear can encode the first track during setup and the next trial while you listen. **Clear audio cache** frees the memory used by saved conversions.

For a guided comparison, turn on **Practice mode** under **Advanced options** before starting a session. Each sample shows **Lossless source** or its codec and preset, including X in ABX. Practice results show how many questions you answered at each quality.

## Hearing Range

Choose **Hearing Range** on **Home**, then select the frequencies you want to test. Start at low volume and use **Play 1 kHz reference** to set a comfortable listening level. Keep the same volume and output device throughout the test.

**Ladder** is the default. It tests frequencies in ascending order, with **Trials per frequency** set to six by default. Open **Advanced options** to adjust this from 1 to 999 or choose **Random**, which tests every selected frequency once per round in shuffled order for six rounds. Golden Ear remembers the Hearing Range difficulty and trial count separately from the codec settings.

Every trial independently plays **0 beeps**, **1 beep**, **2 beeps**, or **3 beeps**, each with a 25% chance. Once the 1.2-second clip ends, press **0**, **1**, **2**, or **3** to submit the number of beeps you heard. Use Space to play or advance. Replaying a trial plays the same count.

Results show exact counts out of all answers, false alarms out of silent trials, and an anytime-valid p-value against 25% guessing, adjusted across all selected frequencies. A frequency counts as detected at adjusted p < 0.05 when you have correctly identified at least two distinct counts at that frequency.

The age labels are published estimates of typical upper frequency limits for age groups. For example, 16.7 kHz is the reference for ages 30–39. The test measures audibility at a single playback level through your own equipment, so the labels provide population context and the result describes your listening setup. [Lawton, HSE report CRR 343/2001, Table 15](https://eprints.soton.ac.uk/10750/) · [UK Health Protection Agency, Table 2.5](https://assets.publishing.service.gov.uk/media/5a7dfba8ed915d74e33ef48e/RCE-14_for_web_with_security.pdf)

## Reading adjusted p-values

Hearing Range and the codec tests show the adjusted p-value alongside an evidence label. The labels describe evidence of performance above the mode’s guessing baseline. Read them alongside the number of correct answers and total trials. [ASA statement on p-values](https://doi.org/10.1080/00031305.2016.1154108)

| Adjusted p | Evidence above chance |
| --- | --- |
| p ≤ 0.001 | Very strong evidence |
| 0.001 < p ≤ 0.01 | Strong evidence |
| 0.01 < p < 0.05 | Evidence |
| 0.05 ≤ p < 0.10 | Weak or inconclusive evidence |
| p ≥ 0.10 | Little evidence |

## Bluetooth presets

Bluetooth presets encode and decode the track locally at 48 kHz. You can listen on any Windows audio output. The scenario labels illustrate where you might encounter each setting. Actual settings depend on the devices and connection, and the tests use a fixed preset throughout each trial.

| Codec | Bitrate | Example |
| --- | ---: | --- |
| AAC-LC | 256 kbps target | Phone and earbuds |
| AAC-LC | 320 kbps target | Higher-rate AAC pair |
| LDAC | 330 kbps | Crowded metro |
| LDAC | 660 kbps | Busy café |
| LDAC | 990 kbps | Quiet study room |
| aptX HD | 576 kbps | Hi-fi at home |
| SBC | 237 kbps | Older car stereo |
| SBC | 345 kbps | Home speaker |

Sony’s Best Effort mode can move among LDAC bitrates as the link changes. aptX HD uses a fixed 576 kbps at 48 kHz. SBC uses the Bluetooth A2DP medium- and high-quality joint-stereo configurations. AAC uses the FFmpeg AAC-LC encoder and will differ from specific devices’ encoders. [Sony LDAC](https://www.sony.co.jp/en/Products/LDAC/) · [Qualcomm aptX HD](https://www.aptx.com/aptx-hd) · [Bluetooth A2DP specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/a2dp_v1-4-1_1752513648/A2DP_v1.4.1/out/en/index-en.html)

## Repeat a clip

Drag across the waveform to select a passage. You can also place the playhead at each boundary and use **Set loop start** and **Set loop end**, while playing or paused. Golden Ear highlights the selected range and repeats it at the same positions for A, B, and X. Use **Clear loop** to resume playback through the whole track. The loop stays selected between trials on the same track and clears when the track changes.

Use **View A/B waveforms** below the main waveform to open a resizable detail window. It opens on the whole track or the selected loop section. Use the magnifier buttons or mouse wheel to zoom in and out. Drag either waveform or the bottom scrollbar to pan across the track. Use **Whole track** to reset the range. In ABX, the popup shows A and B. Identify Hi-Fi unlocks the button after the answer.

## Keyboard controls

| Default key | Action |
| --- | --- |
| J / K / L | Listen to A / B / X |
| `;` | Toggle A/B |
| Space | Play or pause. After answering, start playing the next trial |
| `,` / `.` | Seek backward / forward five seconds |
| U / I | Submit A / B |

On QWERTY, U and I sit above J and K, so you can submit an answer with the same fingers you use to listen to A and B.

Use **Preferences → Shortcuts** to rebind the keys. Tab moves between controls, Enter activates the focused control, and Space toggles a focused checkbox. Use the arrow keys within a group of radio buttons. Tracks up to 15 minutes are supported. Playback uses shared Windows audio output, and the app shows its stream sample rate during each trial.

## Bundled tracks

- Bach’s *Goldberg Variations*, Aria and Variation 1, performed by Kimiko Ishizaka. Both recordings are CC0 and use 24-bit / 96 kHz FLAC.
- Beethoven’s *String Quartet No. 6*, first movement, performed by the Musopen String Quartet. The recording is public domain and uses 24-bit / 48 kHz FLAC.

See the [track credits and licenses](assets/tracks/LICENSE.md) for sources.

## Preferences

**Appearance** follows the Windows app mode by default. Choose **Light** or **Dark** to override it. Windows contrast themes still apply automatically.

**Language** offers English, Simplified Chinese, and Spanish. **Automatic** is the default and uses the first supported language in your Windows display language preferences, with English as the fallback. Appearance, language, and shortcut changes apply immediately and are saved for future launches.
