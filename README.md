# Looperlative USB Aux Out

![Usb Aux pedal](modgui/screenshot-usb-aux.png)

An LV2 sink for the LoopPad / MOD device that sends two stereo buses, AUX1 and
AUX2, to a class-compliant USB audio interface - **alongside** the on-board
outputs, not in place of them.

| | |
|---|---|
| URI | `http://looperlative.com/plugins/usb_aux` |
| Bundle | `usb_aux.lv2` |
| Audio in | 4 (AUX1 L/R, AUX2 L/R) |
| Audio out | 0 |
| License | GPL-3.0 |

## Routing

* An interface with **four or more outputs** carries both buses: AUX1 on
  outputs 1-2, AUX2 on 3-4. Further outputs are silent.
* An interface with **two outputs** carries AUX1. AUX2 goes to the next USB
  interface found, on its outputs 1-2.
* Assignment is sticky. Unplugging an interface frees the buses it carried, and
  the next interface plugged in claims the lowest free bus first.

It is a sink: feed it from a split or a send. Only one instance runs at a time;
a second one reports "Duplicate" and does nothing.

## Latency

About 18 ms at the defaults: the 10 ms ring target plus about 8 ms inside a
full-speed interface (four 48-frame ALSA periods; snd-usb-audio sizes its URB
queue to the ALSA buffer). 13 ms at the 5 ms minimum. Below 5 ms the ring is too
shallow to ride out mod-host's 64-frame bursts. These outputs are therefore not
sample-aligned with the on-board outputs, which suits monitors and effect sends
but not anything summed back with the main mix.

Each interface runs on its own clock. A PI loop holds the ring at its target by
resampling, within ±1000 ppm, and the pedal face shows the correction it settled
on.

## The pedal face

Each bus has a lamp and a readout:

| lamp | readout | meaning |
|---|---|---|
| green | `+138 ppm` | running; the number is the drift correction on that interface |
| unlit | `no device` | no interface has claimed this bus |
| red | `failed` | the interface was found but could not be used (the reason is in `/var/log/mod-host.log`); unplug it and plug it back in to retry |
| amber | `duplicate` | another USB Aux Out on the pedalboard owns the interfaces; this one does nothing |

Under them is the glitch count (dropped input, inserted silence and interface
xruns since the pedalboard loaded). It turns amber above zero, and should stay
at zero. More detail, including which card carries which bus and the ring fill,
is in `/run/usb_aux.stats` on the device, rewritten once a second, but only
while debugging is on.

## Debugging

By default the pedal writes nothing to any filesystem while it runs. A write
costs the audio graph a short run of slow cycles, and none of it is needed on
stage. The glitch count on the pedal face works either way.

To turn debugging on, create the flag file and reload the pedalboard:

```sh
ssh root@HOST 'touch /data/config/usb_aux.debug'
```

That adds the once-a-second `/run/usb_aux.stats` file and a mod-host log line
(`/var/log/mod-host.log`) at most every 10 s while there are glitches. Remove
the file and reload to turn it off. One-off events (an interface claimed, lost
or refused) are always logged.

## Duplicate instances

There is one engine per mod-host process, and the first instance to activate
owns it. Any later instance reports `duplicate` on both buses and ignores its
inputs. If the owner is removed, a duplicate takes over the next time it is
activated, for example when the pedalboard is reloaded.

## Ports

| idx | symbol | |
|---|---|---|
| 0 | `enabled` | `lv2:enabled`, driven by the bypass switch. Bypass sends silence but keeps the interface running. |
| 1 | `latency_ms` | 5-100, default 10. Resampler headroom; the interface's own buffering (~8 ms on a full-speed interface) comes on top. |
| 2-3 | `aux1_status`, `aux2_status` | 0 no device, 1 running, 2 failed, 3 duplicate |
| 4-5 | `aux1_ppm`, `aux2_ppm` | current drift correction |
| 6 | `glitches` | overruns + underflows + xruns since load |
| 7-10 | `aux1_l` ... `aux2_r` | audio in |

## Building

```sh
make                 # native bundle in usb_aux.lv2/
make verify          # lilv check of the native bundle
make images          # regenerate the modgui screenshot and thumbnail

./build-mod.sh                      # cross-build for the device, gate, tarball
./build-mod.sh --deploy root@HOST   # ...and install into /data/mod/lv2
```

`build-mod.sh` uses the LoopPad_Unified rootfs toolchain
(`LOOPPAD_ROOT`, default `~/Sources/LoopPad_Unified`). Besides the gates the other
pedals have, it fails the build if the `.so` needs any library outside libc,
libm and `libasound.so.2`, or one the rootfs does not ship.

After deploying, restart mod-host before mod-ui:

```sh
ssh root@HOST '/etc/init.d/S65modhost restart && /etc/init.d/S66modui restart'
```

## Building without the LoopPad system tree

`build-mod.sh` makes the version that runs on the LoopPad. It needs the LoopPad
system's own build tree, which is not public. To build for an ordinary Linux
computer you only need a C/C++ compiler and the LV2 and ALSA headers (`lv2-dev` and
`libasound2-dev` on Debian and Ubuntu):

```sh
make
```

### For 64-bit ARM Linux

Ubuntu's own ARM cross-compiler works (tested on Ubuntu 24.04):

```sh
sudo apt install make gcc-aarch64-linux-gnu lv2-dev
```

This pedal also needs the ARM version of the ALSA library. Ubuntu keeps ARM
packages on a separate server, so add it once (`noble` is Ubuntu 24.04):

```sh
sudo sed -i '/^Types:/a Architectures: amd64' /etc/apt/sources.list.d/ubuntu.sources
sudo dpkg --add-architecture arm64
sudo tee /etc/apt/sources.list.d/arm64-ports.sources <<'END'
Types: deb
URIs: http://ports.ubuntu.com/ubuntu-ports/
Suites: noble noble-updates noble-security
Components: main universe
Architectures: arm64
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
END
sudo apt update
sudo apt install libasound2-dev:arm64
```

Then build:

```sh
make clean
make CC=aarch64-linux-gnu-gcc
```

This replaces any PC build in `usb_aux.lv2/`. Copy that directory to `~/.lv2/`
on the ARM computer. Built on Ubuntu 24.04, the plugin needs glibc 2.34 or newer
there. It has not been tried on a LoopPad; `build-mod.sh` is still the way to
build for that.

## License

Copyright (C) 2026 Robert Amstadt

This program is free software: you can redistribute it and/or modify it under
the terms of version 3 of the GNU General Public License, as published by the
Free Software Foundation. It comes with NO WARRANTY. See [LICENSE](LICENSE).

On the device the pedal uses the footswitch picture that ships with
[MOD Audio's mod-ui](https://github.com/mod-audio/mod-ui). It is not part of
this repository.
