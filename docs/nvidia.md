# NVIDIA graphics cards

`drivers/gpu/nvidia/`, `CONFIG_DRM_NVIDIA`

One driver, `nvkms`, for all cards whose firmware does most of the work:

| Generation | Cards |
|---|---|
| Turing | GeForce GTX 16xx and RTX 20xx, and the workstation cards of that time |
| Ampere | GeForce RTX 30xx |
| Ada | GeForce RTX 40xx |

It shows a picture on all monitors, in all their modes, and [draws with the card](#3d). Programs use it like any other [graphics card](drm.md). Older cards and those from RTX 50xx on have `simpledrm`, so one monitor in the mode of the BIOS.

> On a real card, it was tried with an RTX 4070 SUPER: the firmware starts, and the console and a desktop are on two monitors with DisplayPort. 3D has not been tried on a real card yet. The other cards were only tested with [a program that behaves like a card](#how-it-was-tested). If the screen stays dark, boot with `nvidia.modeset=0`, and if only the desktop has trouble, with `nvidia.render=0`.

## The firmware

These cards have a processor of their own, the GSP, which runs the larger part of NVIDIA's driver. Its firmware is not part of the kernel. The driver looks for these files, and without them it leaves the card alone:

| Cards | Files in `/lib/firmware/nvidia/` |
|---|---|
| RTX 20xx (TU102, TU104, TU106) | `tu102/gsp/*-570.144.bin`, `tu102/acr/bl.bin` |
| GTX 16xx (TU116, TU117) | `tu116/gsp/*-570.144.bin`, `tu116/acr/bl.bin` |
| Ampere | `ga102/gsp/*-570.144.bin` |
| Ada | `ad102/gsp/*-570.144.bin` |

`*` stands for `gsp`, `bootloader`, `booter_load` and `booter_unload`. They are in [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware), and have to be unpacked if a distribution has compressed them. In Cytosol, install the package `nvidia-firmware`.

It has to be exactly version 570.144, since the messages for the firmware are different in each one.

## 3D

`CONFIG_DRM_NVIDIA_RENDER`

[Mesa](https://www.mesa3d.org) has a driver for these cards, NVK, for Vulkan, and Zink for OpenGL on top of it. It talks to the kernel through the interface of nouveau, the driver of Linux. So the card has the name `nouveau` for programs, version 1.4.1, and `/dev/dri/renderD128` is for everybody.

At the start, the driver lets the card copy something and compares the result. Only if that works, there is 3D. Otherwise the card has the name `nvkms`, shows pictures as before, and programs draw with the processor.

- **Address spaces.** Each program has its own one on the card, and says itself what is where (`VM_INIT`, `VM_BIND`). The upper half, from 2^39 on, is for the kernel.
- **Buffers** are in the memory of the card, or in normal memory that the card can read. If the card is full, there are no more: nothing is moved.
- **Channels** take the commands of a program, for drawing and computing, or for copying (`CHANNEL_ALLOC`, `EXEC`). Each has a thread, `nvkms-channel`, which waits for the fences that a command depends on.
- **Video.** The video engine (NVDEC) has channels, too (`NOUVEAU_FIFO_ENGINE_NVDEC`), for the decoder of NVK. If it does not work, there is only no video.
- **Mistakes.** The firmware reports them, and only the channel that made one is stopped. The same happens if the card does not finish something for 10 seconds.

The driver does not use interrupts of the card. It looks every millisecond whether commands are done, but only while there are some.

## Pictures on the screen

A buffer that is in the memory of the card in one piece is shown where it is, either in lines or in blocks, which the card draws into faster (`IN_FORMATS` lists the modifiers). Everything else, such as the console, is in normal memory, and [`shadow.c`](drm.md#writing-a-driver) copies what has changed.

The time of a vertical blank comes from the line that the card shows at the moment, and a notifier tells when a new picture is on the screen. The mouse pointer is a picture of its own, with up to 256x256 pixels.

## Video memory at the start

A card first clears only the last 256 MB of its memory, and locks the rest until that is cleared as well. The firmware has to fit in there with its heap, and needs some of it for the engines. The heap is as large as with NVIDIA's own driver (`_kgspCalculateFwHeapSize()` in [`kernel_gsp.c`](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/nvidia/src/kernel/gpu/gsp/kernel_gsp.c)): 128 MB for a card with 12 GB.

## Options

| Kernel command line | Effect |
|---|---|
| `nvidia.modeset=0` | Leaves NVIDIA cards alone |
| `nvidia.render=0` | No 3D: programs draw with the processor |
| `video=DP-1:1920x1080` | The size of the console [on a connector](drm.md#trying-it) |

## How it works

| File | Contents |
|---|---|
| `device.c` | Finding the card, and the order of everything |
| `bios.c` | The BIOS of the card, which contains a program that is needed |
| `falcon.c` | Starting programs on the small processors of the card |
| `gsp.c` | Preparing and starting the firmware |
| `rpc.c` | Messages to the firmware and back |
| `memory.c` | Memory of the card, and memory that it can read |
| `disp.c` | The display engine: channels, heads, pictures, mouse pointers |
| `output.c` | Connectors: finding monitors, their EDID, DisplayPort and HDMI |
| `render.c` | 3D: starting it, the test, mistakes, and commands that never end |
| `context.c` | What the graphics engine needs for each channel |
| `space.c` | The address spaces of programs |
| `buffer.c` | Buffers of programs |
| `channel.c` | Channels, and sending commands to them |
| `ioctl.c` | The interface of nouveau |
| `nv.h`, `disp.h`, `render.h` | What these files share |
| `nvrm.h` | Structures of the firmware, from NVIDIA's open driver |

1. A thread waits for the root filesystem and loads the files.
2. `simpledrm` stops writing to the screen, as its memory cannot be reached in the meantime.
3. The clock of the card is set, as the firmware uses it, and interrupts that the BIOS has left on are switched off.
4. The card gets a page of normal memory. It reads that page to be sure that everything it wrote before has arrived, and the firmware expects that.
5. A program from the BIOS (FWSEC) protects the end of the memory. Another one (the booter) checks the firmware, copies it there and starts it.
6. The driver tells the firmware about the computer, and asks which connectors there are.
7. It takes the screens over.
8. It starts 3D and tests it.
9. Every 200 ms, the driver looks for messages, for example that a monitor was plugged in.

Before a shutdown, the firmware is stopped and the protection removed, so that the next system can use the card.

If something fails before step 7, the mode of the BIOS stays. If it fails later, the screen is dark, but the system runs, and the reason is in the log.

## If it does not work

`dmesg | grep nvkms` shows how far it came. These messages are the most useful ones:

| Message | Meaning |
|---|---|
| `the card is not ready` | The card has not finished its own start |
| `FWSEC …`, `SEC2: a program has failed` | The firmware was not accepted or could not be loaded |
| `the firmware says: …` | An error inside of the firmware, in its own words |
| `the firmware says: Xid 56 CMDre 1 228 10 …` | The display engine did not accept a value: channel, method and data, in hexadecimal. A mistake in `disp.c` |
| `request 0x1001 has failed: 0x59` | The firmware runs, but could not set up the card. The second number is from [`nvstatuscodes.h`](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/570.144/src/common/sdk/nvidia/inc/nvstatuscodes.h) |
| `memory …`, `register …`, `message …`, `record …` | The state of the card and the data of all errors, if the firmware could not start. Please send the whole log |
| `there is already firmware on the card` | It was not stopped the last time. Switch the computer off and on again |

## Limitations

- Only one of the video engines is used, for decoding. There is no encoding.
- The version stays at 1.4.1, as Mesa expects compressed memory from 1.4.2 on. So a Mesa that is not from Cytosol does not look for the video engine.
- Memory of the card is never moved to normal memory, so a program gets an error if there is not enough.
- No sound over HDMI and DisplayPort.
- HDMI only up to 340 MHz, which is 4K at 30 Hz. DisplayPort is up to HBR3 (8.1 GBit/s for each lane), without compression, so 4K up to about 95 Hz.
- No monitors that are chained (MST), 10 bits per color, HDR or variable refresh rates.
- Fans and clocks are controlled by the firmware. There is nothing to read or set them.
- Pictures that programs draw with the processor can tear.

## How it was tested

QEMU has no such card. The driver ran with a program that took its place over `vfio-user`. It checked the original firmware files and their signatures, each message, all commands of the display engine and the tables in the memory of the card, and saved the picture:

- cards of all three generations, with up to three monitors, over DisplayPort and HDMI
- every mode of three monitors, and the picture on the screen, pixel by pixel
- monitors that are plugged in and out, and cables that are too bad for the full speed
- 27 kinds of failures, from damaged files to a display engine that does not answer
- 3D: the page tables, and all commands that copy. Xorg, IceWM and `glxgears` run with Mesa, with full-screen windows, mouse pointers and commands that never end

The program cannot run shaders, which is what really draws. So whether a picture made with 3D is right can only be seen on a real card.

The tests find mistakes in the driver, but not wrong assumptions about the hardware. These come from nouveau, the driver of Linux.
