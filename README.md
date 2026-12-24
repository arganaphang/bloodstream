<p align="center"><img src="docs/logo.png" width="160" alt="Bloodstream logo: a pixel-art blood drop with a pedal knob in it"></p>

<h1 align="center">Bloodstream</h1>

A pixel-art guitar pedalboard for macOS. Plug in through your audio interface, drag pedals into any
order, and play. Written in Blood, with a small CoreAudio host in C.

![The board, with twelve pedals in two rows](docs/board.png)

Chain up to 12 pedals from ten types:

| Pedal | Variants |
|---|---|
| Booster | Clean, Treble, Mid Push |
| Overdrive | Green, Clear, Blues |
| Distortion | Hard Clip, Scoop, Fuzz |
| EQ | 3 Band, Graphic, Parametric |
| Chorus | Classic, Ensemble, Vibrato |
| Delay | Digital, Analog, Tape |
| Reverb | Room, Plate, Spring, Hall |
| Amp | Clean, Crunch, Hi Gain |
| Cab | 1x12, 2x12, 4x12, your own impulse response |
| Tuner | Thru, Mute |

## Screenshots

The board fills any window and rearranges the pedals to keep them as large as possible.

| Fullscreen | Tall window |
|---|---|
| <img src="docs/fullscreen.png" width="560" alt="Fullscreen: two rows of six pedals"> | <img src="docs/tall.png" width="220" alt="Tall window: three rows of four pedals"> |

## Run it

You need macOS, the Blood compiler (built with 0.0.19) and the Xcode command line tools.

    ./bundle.sh && open dist/Bloodstream.app

The first launch asks for microphone access: that is how macOS guards every audio input, including
interfaces. Output starts muted. Plug in, watch the IN meter, turn your speakers down, then click
MUTED. Escape mutes at any time.

For the least delay, pick the same interface under IN and OUT. The top bar shows the delay the
driver reports; built-in speakers add a lot.

## Use it

- Drag a knob up or down; hold Shift for fine control, double-click to reset, or scroll over it.
- Click the footswitch to bypass, the arrows to change variant, X to remove. Drag a pedal to move it.
- A cab set to USER IR loads a WAV file; click the pedal to choose another.
- SAVE keeps the board in the preset slot shown. Presets live in `~/Library/Application Support/Bloodstream`.
- EXPORT writes the board to a `.bsrig` file and IMPORT opens one. Your cab WAV travels inside the file, so
  only share cabs you are allowed to pass on.

## Source

- `src/dsp.blood`: the signal chain. Runs on the audio thread, so it must not allocate or block.
- `src/pedals.blood`: every pedal, variant and knob range, shared by the engine and the board.
- `src/rig.blood`, `src/cabs.blood`, `src/tuner.blood`: chain model, impulse responses, pitch detection.
- `src/packfile.blood`: the `.bsrig` binary format, described at the top of the file.
- `src/board.blood`, `src/pix.blood`, `src/font.blood`: interaction, layout and drawing. The pedal grid reflows to fit the window.
- `src/main.blood`: window, files, and the link to `native/audio_mac.c`.
- `tools/logo.py`: draws the logo and app icon.

`blood test` checks the signal chain. `blood run -- bench` measures CPU use.

## License

[MIT](LICENSE)
