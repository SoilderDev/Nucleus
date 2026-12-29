# Sound

`kernel/sound/`, `drivers/sound/`, `<nucleus/sound/>`

Sound works like ALSA in Linux: the same files, structures and `ioctl` numbers for programs, and nearly the same functions for drivers. Programs that use alsa-lib, such as `aplay`, `arecord`, `amixer` and `speaker-test`, run unmodified.

| File | Contents |
|---|---|
| `core.c` | Cards and what they consist of, `/dev/snd`, `/proc/asound` |
| `control.c` | Controls such as volumes, and events about them |
| `pcm.c` | Devices for streams of samples, their buffers and files in `/proc` |
| `pcm_params.c` | Finding parameters that the program and the hardware agree on |
| `pcm_native.c` | States, `ioctl`, `mmap` and `poll` of streams |
| `pcm_lib.c` | Positions in the buffer, copying samples, silence, underruns |
| `format.c` | Formats of samples |
| `timer.c` | `/dev/snd/timer` |

`CONFIG_SOUND` turns all of it off. Drivers have their own options.

| Driver | Option | Cards |
|---|---|---|
| `drivers/sound/virtio_snd.c` | `SND_VIRTIO` | Virtual machines (`virtio-sound-pci` in QEMU) |

| `drivers/sound/hda_*.c` | `SND_HDA_INTEL` | High Definition Audio: nearly every PC since 2005, and HDMI and DisplayPort of graphics cards |
| `drivers/sound/ac97.c` | `SND_INTEL8X0` | AC'97 of chipsets by Intel, NVIDIA and AMD from about 1998 to 2005, and VirtualBox |
| `drivers/sound/usb_*.c` | `SND_USB_AUDIO` | USB: headsets, microphones, DACs and so on, with version 1 or 2 of the audio class |

## Trying it

QEMU needs a sound card, and something that plays its sound. `pipewire` can also be `pa`, `alsa` or `wav,path=out.wav`:

```sh
-audiodev pipewire,id=snd -device virtio-sound-pci,audiodev=snd
```

The other cards are `-device intel-hda -device hda-duplex,audiodev=snd`, `-device AC97,audiodev=snd` and `-device qemu-xhci -device usb-audio,audiodev=snd`.

`make test SOUND=pipewire` does this too. Without `SOUND`, the card is there, but silent.

| File | Purpose |
|---|---|
| `/dev/snd/controlC0` | Controls of card 0 |
| `/dev/snd/pcmC0D0p`, `pcmC0D0c` | Device 0 of card 0, for playing and for recording |
| `/dev/snd/timer` | Timers |
| `/proc/asound/cards`, `devices`, `pcm`, `timers` | What there is |
| `/proc/asound/card0/codec#0`, `stream0` | What an HDA codec or a USB card consists of |
| `/proc/asound/card0/pcm0p/sub0/` | `info`, `hw_params`, `sw_params` and `status` of a stream |
| `/sys/class/sound/` | The same devices in [`/sys`](sysfs.md) |

Only root may open the files in `/dev/snd`, unless user space changes their group or mode.

## How a stream works

The samples of all channels at one time are a frame. The program and the hardware share a ring buffer of frames, which is divided into periods. After each period the hardware causes an interrupt.

- `appl_ptr` is where the program continues, and `hw_ptr` where the hardware is. Both count up to `boundary`, a multiple of the buffer size, so a full buffer is not mistaken for an empty one.
- When playing, an empty buffer is an underrun; when recording, a full one is an overrun. The stream stops in the state `XRUN`, and the program gets `EPIPE` until it prepares the stream again. A larger `stop_threshold` turns this off.
- Draining plays what is left, including a last part of a period.
- Linked streams start and stop together. They then share one lock.

To choose parameters, the program sends the values it accepts, and the kernel removes those that the hardware cannot do. Rules connect the parameters, for example the size of a period in frames, in bytes and in microseconds.

## Writing a driver

A driver makes a card, adds devices and controls, and registers all of it at once:

```c
static int example_probe(struct pci_dev* pdev) {
    struct snd_card* card;
    struct snd_pcm* pcm;
    int error = snd_card_new(&pdev->dev, -1, NULL, sizeof(struct example), &card);

    if (error) return error;

    snprintf(card->driver, sizeof(card->driver), "example");
    snprintf(card->shortname, sizeof(card->shortname), "Example");
    snprintf(card->longname, sizeof(card->longname), "Example at %s", pdev->dev.name);

    // Device 0, with one stream for playing and none for recording
    error = snd_pcm_new(card, "Example", 0, 1, 0, &pcm);

    if (!error) {
        snd_pcm_set_ops(pcm, SNDRV_PCM_STREAM_PLAYBACK, &example_ops);
        error = snd_pcm_set_managed_buffer_all(pcm, DMA_BIT_MASK(32), 256 * 1024);
    }
    if (!error)
        error = snd_card_register(card);
    if (error)
        snd_card_free(card);

    return error;
}
```

`struct snd_pcm_ops` has the functions for streams:

| Function | Task |
|---|---|
| `open` | Set `runtime->hw` to what the hardware can do, and add rules with `snd_pcm_hw_constraint_*` |
| `hw_params`, `hw_free` | The parameters are chosen, or not needed any more. Both can be called more than once |
| `prepare` | Go back to the start of the buffer |
| `trigger` | Start, stop or pause. It has the lock of the stream, so it cannot sleep |
| `pointer` | Return the position of the hardware in the buffer, in frames |
| `sync_stop` | Optional: wait until the hardware has really stopped |
| `ack` | Optional: the program has moved `appl_ptr` |
| `close` | Undo `open` |

The buffer is at `runtime->dma_area`, and at `runtime->dma_addr` for the device. Call `snd_pcm_period_elapsed(substream)` after each period, without holding a lock that `trigger` or `pointer` takes.

When the hardware disappears, call `snd_card_disconnect`, then `snd_card_free_when_closed`. The first one stops all streams and waits for functions of the driver that are running. Afterwards only `card->private_free` is called, when the last program has closed its files.

### Controls

```c
static const DECLARE_TLV_DB_SCALE(volume_db, -6000, 100, 1);    // from -60 dB, in steps of 1 dB

static const struct snd_kcontrol_new volume = {
    .iface = SNDRV_CTL_ELEM_IFACE_MIXER,
    .name = "Master Playback Volume",
    .access = SNDRV_CTL_ELEM_ACCESS_READWRITE | SNDRV_CTL_ELEM_ACCESS_TLV_READ,
    .info = volume_info,
    .get = volume_get,
    .put = volume_put,
    .tlv.p = volume_db,
};

error = snd_ctl_add(card, snd_ctl_new1(&volume, chip));
```

`put` returns 1 if the value has changed; programs that wait for events are then told. If the hardware changes a value, call `snd_ctl_notify`.

### Differences to Linux

- After `snd_card_disconnect` no function of the driver is called except `private_free`. Linux may still call `close` and `hw_free`.
- `runtime->state` and `runtime->hw_ptr` are private to the kernel, and programs map a copy.
- `STOP` can follow `PAUSE_PUSH` directly.

## The virtio driver

The driver sends one message for each period, and the device returns it when the period has been played or recorded. It asks the device for streams, formats and rates. Messages have to be complete before they are sent, so programs report every change of `appl_ptr` with an `ioctl`, and cannot take samples back.

## High Definition Audio

| File | Contents |
|---|---|
| `hda_controller.c` | The PCI device: commands to the codecs, streams |
| `hda_codec.c` | What a codec consists of |
| `hda_generic.c` | Jacks, speakers and microphones |
| `hda_hdmi.c` | HDMI and DisplayPort |

A codec is a graph of converters, mixers, selectors and pins. The firmware of the board says what is connected to each pin. From that, the driver finds the ways between converters and pins by itself, so it needs no knowledge about a codec. Linux does the same if it has no special driver.

- `Master Playback Volume` is the volume of everything. Each output has one of its own as well.
- `Auto-Mute Mode` turns off the speakers or line outputs while headphones are plugged in.
- `Input Source` chooses what is recorded, and `... Boost Volume` amplifies microphones.
- Each connector for HDMI or DisplayPort is a device from number 3 on. The driver tells the monitor about the format, and `ELD` has what the monitor can play.

Some boards, mostly laptops, need more, such as switching on an amplifier. Linux has a table with hundreds of them, and Nucleus has not. If everything looks right but there is no sound, this is probably why.

## USB

| File | Contents |
|---|---|
| `usb_audio.c` | Finding the interfaces of a card |
| `usb_stream.c` | Formats and streams |
| `usb_mixer.c` | Volumes, switches and inputs |

Each setting of an interface has one format. The driver looks for one that fits, and offers the program what all of them together can do.

A few transfers with up to 5 ms of sound each are always under way. `hw_ptr` is where the next one starts, and `delay` says how much is still on its way. The clock of a card differs a little from that of the bus: asynchronous cards tell the driver how many frames they want.

Cards that play and record with one clock need the same rate for both.

## Testing

`tests/run.sh` attaches two virtio cards, or others with `SOUND=hda` or `SOUND=ac97`. One writes what is played to `sound.wav`, and the other one records. `tests/sound` checks the interface, and `tests/sound --check sound.wav` then compares the file with the samples that were played.

The test never uses other cards than those of virtio, unless `SOUND_DRIVER` has the name of another driver, as in `/proc/asound/cards`. So on your computer it is skipped. It also passes in a virtual machine with Linux, if `SOUND_ON_LINUX=1` is set. That is a way to compare the behaviour.

## Limitations

- No MIDI, sequencer, OSS files, `hwdep`, compressed streams or channel maps.
- alsa-lib's `dmix` and `dsnoop`, which let several programs share a stream, need System V IPC. That is missing, so a card plays the sound of one program for each of its streams, unless a sound server mixes them.
- HDA: no fixes for single boards, no digital microphones of laptops that need the DSP of the chipset (SOF), and no compressed formats over HDMI or S/PDIF.
- USB: only at xHCI controllers. No version 3 of the audio class, and no cards that need the vendor's own protocol. Asynchronous cards whose feedback is the rate of what they record run with their nominal rate.
- The virtio driver does not support controls, jacks and channel maps of the device. QEMU has none by default.
- Streams that are not interleaved are supported by the framework, but no driver uses them.
