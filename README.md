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
