# Dream DRM Receiver 2.2.x

Standalone DRM (Digital Radio Mondiale) decoder with xHE-AAC audio decoding support.

## Quick Start

### Build with Docker (Recommended)

```bash
# Build with docker (Multi-architecture)
## arm64
docker buildx build --platform linux/arm64 -t dream-drm:arm64 .
docker run --rm -v "$(pwd)/output:/output" dream-drm:arm64 \
    sh -c "cp /usr/local/bin/dream /output/dream-arm64"

## amd64
docker buildx build --platform linux/amd64 -t dream-drm:amd64 .
docker run --rm -v "$(pwd)/output:/output" dream-drm:amd64 \
    sh -c "cp /usr/local/bin/dream /output/dream-amd64"

## armv7
docker buildx build --platform linux/arm/v7 -t dream-drm:armv7 .
docker run --rm -v "$(pwd)/output:/output" dream-drm:armv7 \
    sh -c "cp /usr/local/bin/dream /output/dream-armv7"

## warning: clear all docker build cache on demand
docker buildx prune -af

```

### Build with Local Script

```bash
# Build Dream (console mode, no GUI)
### debian build
./build-debian-console.sh

# Or build directly with OpenWebRX+ preset (console + fdk-aac, disables gps/sndfile/alsa)
qmake CONFIG+=owrx dream.pro && make -j$(nproc)

# Run
./dream --help

```

## Console Usage & Audio Service Selection

### Headless / Non-TTY Audio Service Selection

Use `--audio-service <1-4>` to choose the initial audio service (1-based, default `1`) when running Dream without an interactive TTY (e.g. piped SDR streams, systemd services, or OpenWebRX+):

```bash
# Decode the 2nd audio service in headless pipe mode
./dream -c 6 --sigsrate 48000 --audsrate 48000 --audio-service 2 -I - -O -
```

### Interactive Console Hotkeys

When running in an interactive terminal (`ConsoleIO`), the following hotkeys are available:

| Key | Action |
| --- | --- |
| `1` - `4` | Select audio service 1...4 |
| `Space` | Toggle between signal info and service info |
| `F` | Display both signal info and service info |
| `N` | Toggle console display on/off |
| `Q` / `Ctrl-C` | Quit |

## Features

✅ **xHE-AAC Decoding Support**
- Uses FDK-AAC v2 codec
- Supports USAC (Unified Speech and Audio Coding)
- All SourceForge forum fix patches applied

✅ **Local Socket Status Monitoring**
View status in terminal:
```
socat UNIX-CONNECT:/tmp/dream_status.sock -
```


✅ **Console Mode**
- No Qt GUI dependency
- Suitable for server/headless systems
- Can receive SDR data streams via pipe
- Standalone binary

✅ **Fixed Issues**
- Frame boundary calculation error (`xheaacsuperframe.cpp`)
- Buffer overflow (`AudioSourceDecoder.cpp`)
- Division by zero crash (`AudioSourceDecoder.cpp`)
- USAC compilation support (`fdk_aac_codec.cpp`)

## Base code
code is based on:
svn://svn.code.sf.net/p/drm/code/branches/dream-rafa

xhe aac decode fix

## Dream needs libraries
```
# libpcap and libspeexdsp
apt-get update && apt-get install -y libpcap0.8 libspeexdsp1


# FDK-AAC
## arm64
wget http://mirrors.aliyun.com/debian/pool/non-free/f/fdk-aac/libfdk-aac2_2.0.2-1_arm64.deb
dpkg -i libfdk-aac2_2.0.2-1_arm64.deb

## armv7
wget http://mirrors.aliyun.com/debian/pool/non-free/f/fdk-aac/libfdk-aac2_2.0.2-1_armhf.deb
dpkg -i libfdk-aac2_2.0.2-1_armhf.deb

## amd64
wget http://mirrors.aliyun.com/debian/pool/non-free/f/fdk-aac/libfdk-aac2_2.0.2-1_amd64.deb
dpkg -i libfdk-aac2_2.0.2-1_amd64.deb


apt -f install -y
```

## Documentation

- **[SourceForge Forum](https://sourceforge.net/p/drm/discussion/general/thread/01c6e64c3b/)** - xHE-AAC fixes discussion

## License

GPL v2 - See LICENSE file for details

## Acknowledgments

xHE-AAC fix contributors:
- John (KiwiSDR) - Original patches
- Tarmo Tanilsoo - Linux validation
- Rafael Diniz - Integration testing
- Julian Cable - Dream maintenance
