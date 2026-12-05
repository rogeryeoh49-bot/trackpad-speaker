# Trackpad Speaker

I made my MacBook’s trackpad play music.

Inspired by [NoSpeaker](https://github.com/os6/nospeaker).

## Download

```sh
curl -fLO https://github.com/rogeryeoh49-bot/trackpad-speaker/releases/download/v0.1.0/Trackpad-Speaker-v0.1.0-macOS-universal.zip
```

## Install

Use a MacBook with a built-in Force Touch trackpad. The prototype was tested on an Apple silicon MacBook Air.

Unzip the download. To build from source, clone this repo and run `./build.sh` with Xcode Command Line Tools. Then run this from the project directory.

```sh
sudo ./install.sh
```

The prebuilt ZIP uses an ad-hoc signature. The installer adds a Core Audio HAL plug-in to `/Library/Audio/Plug-Ins/HAL` and installs a local audio relay. Restart macOS, then run `./helper.sh start` and select **Trackpad Speaker** in Sound settings. The regular system volume slider controls the vibration strength.

For a direct hardware sweep, double-click `Trackpad Sweep.command` or run `./"Trackpad Sweep.command"`. Add `--low` for the 40–120 Hz sweep.

## Uninstall

Switch to the built-in speakers, run `./helper.sh stop` and `sudo ./uninstall.sh`, then restart macOS.

The trackpad path uses macOS’s private MultitouchSupport API. Audible results vary with the hardware. Third-party notices for Apple’s [NullAudio example](https://developer.apple.com/documentation/coreaudio/creating-an-audio-server-driver-plug-in) and [NoSpeaker](https://github.com/os6/nospeaker) are in [licenses](licenses/).

## Compatibility

| Setup | Status |
| --- | --- |
| Apple silicon MacBook Air with built-in Force Touch trackpad | Prototype tested; see limitations above |
| Other MacBooks with built-in Force Touch trackpads | Not confirmed here; audible results may differ |
| External Magic Trackpad or non-Force Touch trackpad | Not documented as supported |

## Troubleshooting

Run helper commands from the extracted project directory as the logged-in user, without `sudo`.

- **Trackpad Speaker is missing from Sound settings:** confirm installation completed, then restart macOS so Core Audio can load the HAL plug-in.
- **The output is listed but silent:** select Trackpad Speaker, play audio, check system volume, then run `./helper.sh status`. Run `./helper.sh start` if the helper is not loaded. The hardware sweep described above can help distinguish an audio-routing issue from hardware behavior.
- **Stop the experiment:** select the built-in speakers and run `./helper.sh stop`. Use the uninstall instructions above to remove the installed components.

For source developers, `./verify.sh` builds a temporary test binary and checks the local XPC PCM relay, including overflow, drain and disconnect handling. It requires macOS Command Line Tools and a graphical login. A passing relay check does not verify audible output or hardware compatibility.
