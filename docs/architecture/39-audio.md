## Audio: PCM Playback Service and Sound Drivers

> **Documentation status: Mixed reference and proposal.** The audio service, the
> client bindings, `play` and its decoders, the virtio-snd and AC'97 drivers,
> the midi service and the media player are implemented; the Intel HDA driver
> (#452) and capture (#454) are proposed. Work is tracked by the issues
> labelled `area:audio`.

**Related**: [Process and IPC](09-process-and-ipc.md) (endpoints, class
discovery), [DMA and Transfers](12-dma-transfers.md) (transfer buffers,
borrows, CPU windows, DMA regions), [Drivers and Services](15-drivers-and-services.md),
[Device Manager](16-device-manager-and-bus-enumeration.md),
[Networking](22-networking-virtio-net-and-stack.md) (the ring data plane this
reuses), [Coroutines and Futures](32-coroutines-futures-promises.md),
[ABI IDL and Error Model](34-abi-idl-and-error-model.md).

---

### Goal

Applications play PCM audio through one system **audio service**. The service
hides which sound card is present, converts every stream to one canonical
format and mixes them. Each card has a **driver** that plays that canonical
stream and nothing else.

Cards, in implementation order:

| Card | QEMU device | Transport | Interrupt | Architectures |
|------|-------------|-----------|-----------|---------------|
| virtio-snd | `virtio-sound-pci` | virtio 1.2 §5.14 (controlq, eventq, txq, rxq) | MSI-X | x86_64, aarch64 |
| AC'97 | `AC97` | PCI bus master, I/O BARs (NAM, NABM), 32-entry BDL | INTx | x86_64 |
| Intel HDA | `intel-hda` / `ich9-intel-hda` + `hda-output` | MMIO, CORB/RIRB verbs, per-stream BDL | MSI | x86_64 |

### Scope and Non-Goals

- **In scope:** PCM playback, several concurrent client streams, software
  mixing and format conversion, per-stream and master software volumes,
  position and latency queries, card hot-restart (a driver that ends and is
  restarted by its supervisor).
- **Later:** capture (the same shape with the data direction reversed, #454),
  choosing among several output devices (#570), a mixer CLI (#568).
- **Not in scope:** compressed formats and synthesis in the service (both
  happen above it, see "Music"), hardware mixing, ISA sound cards
  (SB16 needs an 8237 ISA-DMA mediator and boundary-constrained buffers below
  16 MiB; it is not planned).

---

### Topology

```
 app ── libsys audio client (C header, Zig binding)
  │  control: AUDIO_IPC_* on the "audio" class endpoint
  │  data:    stream ring in an APP-owned transfer buffer
  ▼
 audio service (src/services/audio, Zig)
  │  converts, mixes, applies volume; one device stream per card
  │  control: PCM_IPC_* on the "pcm" class endpoint
  │  data:    device ring in a SERVICE-owned transfer buffer
  ▼
 pcm driver: virtio_snd | ac97 | hda (src/drivers/sound, Zig)
  │  copies each period from the device ring into its own DMA region
  ▼
 sound card
```

The service and the drivers are WASM processes. Neither is a native service:
both map the ring they are lent with `xfer_buffer_map_borrow`.

### Canonical Format

Every device stream is **S16LE, stereo, 48 000 Hz**: 4 bytes per frame,
interleaved left then right. All three cards play it natively (AC'97 without
VRA is fixed at 48 kHz). Drivers never convert; they reject any other format.

The service accepts client streams in U8 or S16LE, mono or stereo, at
8 000-48 000 Hz, and converts each to the canonical format before mixing:
widening, channel duplication, then linear resampling. Mixing sums samples in
32 bits and saturates to 16. Each stream's own volume scales its samples as
they are added; the master volume scales the mix.

---

### Data Plane: Two Hops, Two Rings

Every byte of PCM moves through a `wasmos/ringbuf.h` single-producer
single-consumer byte ring. That header is the authority on the ring layout,
the free-running `write`/`read` indices and the acquire/release ordering.
IPC carries only control requests and doorbells, never samples.

| Hop | Ring owner | Producer | Consumer | Consumer maps it with |
|-----|-----------|----------|----------|-----------------------|
| app → service | the app (the client of the hop) | app | service | `xfer_buffer_map_borrow(borrow, READ\|WRITE)` |
| service → driver | the service (the client of the hop) | service | driver | `xfer_buffer_map_borrow(borrow, READ\|WRITE)` |

- **The client of each hop owns its ring**
  ([DMA and Transfers](12-dma-transfers.md), "The object / owner / borrow
  model"). The app acquires its stream ring and lends it to the service; the
  service acquires the device ring and lends it to the driver. A server never
  owns a ring it hands to a client.
- **The consumer maps READ|WRITE.** It writes the ring's `read` index, so a
  read-only window is not enough. The owner maps its own ring with
  `xfer_buffer_map`.
- **Whole frames only.** A producer writes only multiples of the stream's
  frame size; a consumer reads only multiples of it.
- **Ring lifetime.** A ring lives exactly as long as its owner's borrow. When
  the owner exits, releases the ring or unborrows it, the kernel detaches the
  consumer's window at once: the consumer reads zeros, never frames the owner
  gave back. Samples the consumer has not taken yet are lost. An app that
  needs its last samples played waits until `read` reaches `write` before it
  closes the stream or exits (the same rule as
  [Networking](22-networking-virtio-net-and-stack.md), "Ring lifetime").
- **The driver owns DMA memory.** The device never reads the device ring. The
  driver copies each period into its own DMA region (`region_alloc`, doc 12
  "Driver-Owned DMA Regions"), which the card reads. At 192 KB/s, one copy per
  period costs nothing that matters, and the ring stays independent of each
  card's descriptor format (virtio buffers, AC'97 BDL, HDA BDL).

The ring is reached through a small interface in the service, so moving a hop
to another transport stays local to that interface.

---

### Control Plane

All requests follow the system IPC rules:

- A request with more than a handle and a value carries a **descriptor** in a
  transfer buffer the client owns: `arg0 = buffer_id`, `arg1 = offset`,
  `arg2 = size` ([skills/wasmos-add-opcode](../../skills/wasmos-add-opcode/SKILL.md),
  Step 0).
- No synchronous request/reply. The service answers an `OPEN` with a deferred
  reply once the device stream is ready. Drivers come up through
  `async_initialize`.
- Every failure that leaves a process is a packed code from the `audio` error
  domain (below).

#### The `audio` protocol (app ↔ service)

| Opcode | Direction | Arguments | Answer |
|--------|-----------|-----------|--------|
| `AUDIO_IPC_OPEN_REQ` | app → service | descriptor `wasmos_audio_stream_open_t` | `RESP`: `arg1` stream id, `arg2` period bytes in the stream's format |
| `AUDIO_IPC_START_REQ` | app → service | `arg0` stream id | `RESP` |
| `AUDIO_IPC_STOP_REQ` | app → service | `arg0` stream id | `RESP` |
| `AUDIO_IPC_CLOSE_REQ` | app → service | `arg0` stream id | `RESP` |
| `AUDIO_IPC_SET_VOLUME_REQ` | app → service | `arg0` master volume, 0..65536 (Q16) | `RESP` |
| `AUDIO_IPC_SET_STREAM_VOLUME_REQ` | app → service | `arg0` stream id, `arg1` volume, 0..65536 (Q16) | `RESP` |
| `AUDIO_IPC_POSITION_REQ` | app → service | `arg0` stream id | `RESP`: `arg1` frames played, `arg2` latency frames (see "Position and Latency") |
| `AUDIO_IPC_SPACE` | service → app | `arg0` stream id | notification, no answer |

```c
typedef struct __attribute__((packed)) {
    uint16_t version;          /* WASMOS_AUDIO_STREAM_OPEN_VERSION (1) */
    uint16_t bytes;            /* sizeof(wasmos_audio_stream_open_t) */
    uint32_t direction;        /* WASMOS_AUDIO_DIR_PLAYBACK (1) */
    uint32_t sample_format;    /* WASMOS_AUDIO_FMT_U8 (1) | WASMOS_AUDIO_FMT_S16LE (2) */
    uint32_t channels;         /* 1 or 2 */
    uint32_t rate;             /* 8000..48000 Hz */
    uint32_t ring_buffer_id;   /* the app-owned stream ring */
    uint32_t ring_borrow_id;   /* the app's grant of it to the service */
    uint32_t ring_bytes;       /* the ring region, header included */
} wasmos_audio_stream_open_t;
```

A stream belongs to the endpoint that opened it; any other caller is refused,
including for its volume and position.
The service closes every stream of an endpoint whose owner ends.

#### The `pcm` protocol (service ↔ driver)

| Opcode | Direction | Arguments | Answer |
|--------|-----------|-----------|--------|
| `PCM_IPC_OPEN_REQ` | service → driver | descriptor `wasmos_pcm_stream_open_t` | `RESP`: `arg1` stream id, `arg2` period bytes the device uses |
| `PCM_IPC_START_REQ` | service → driver | `arg0` stream id | `RESP` |
| `PCM_IPC_STOP_REQ` | service → driver | `arg0` stream id | `RESP` |
| `PCM_IPC_CLOSE_REQ` | service → driver | `arg0` stream id | `RESP` |
| `PCM_IPC_PERIOD` | driver → service | `arg0` stream id, `arg1` periods played, `arg2` underruns, `arg3` ring frames played (all free-running) | notification, no answer |

```c
typedef struct __attribute__((packed)) {
    uint16_t version;          /* WASMOS_PCM_STREAM_OPEN_VERSION (1) */
    uint16_t bytes;            /* sizeof(wasmos_pcm_stream_open_t) */
    uint32_t rate;             /* 48000: the canonical format is the only one */
    uint32_t channels;         /* 2 */
    uint32_t sample_format;    /* WASMOS_AUDIO_FMT_S16LE (2) */
    uint32_t period_bytes;     /* requested; the RESP names the one in force */
    uint32_t periods;          /* periods the driver keeps queued on the device */
    uint32_t ring_buffer_id;   /* the service-owned device ring */
    uint32_t ring_borrow_id;   /* the service's grant of it to the driver */
    uint32_t ring_bytes;       /* the ring region, header included */
} wasmos_pcm_stream_open_t;
```

One device stream per card is enough for the service: it mixes before the
driver. A driver refuses a second concurrent open on the same output.

---

### Clocking, Doorbells and Underrun

**The card is the clock.** Nothing in the chain counts time on its own.

1. Each completed period is an event in the driver's loop: a used tx buffer
   (virtio-snd), an IOC interrupt (AC'97), a BCIS interrupt (HDA). The driver
   refills that period's DMA slot from the device ring and sends
   `PCM_IPC_PERIOD`.
2. On `PCM_IPC_PERIOD` the service mixes ahead. It keeps the device ring at a
   target fill of two periods, pulling each client stream's share from its
   ring, converted and resampled.
3. Whenever the service took data from a client ring that its producer had
   filled, it sends `AUDIO_IPC_SPACE`. The app writes more on that event,
   never by polling.

Doorbells use the edge discipline of [Networking](22-networking-virtio-net-and-stack.md)
("Doorbells and wakeups"): the side that publishes an index checks the edge
after publishing; the side that waits re-checks the index after arming its
wait.

**Underrun.** A driver that finds less than a period in the device ring plays
silence for it and counts an underrun. That count rides every
`PCM_IPC_PERIOD`. A client stream that runs dry contributes silence to the mix
and does not hold up any other stream. Underruns are visible, never fatal.

**Latency** is the device ring fill plus the periods queued on the card: with
10 ms periods, two periods of fill and two queued on the device, about 40 ms.

#### Position and Latency

The service counts **device frames**, every output frame it has written to a
device stream since it started. Each mix pass writes a run of device frames,
and a client stream fills a prefix of that run (it contributes until its ring
runs dry). The service records, per stream, its last contiguous run of device
frames and where the run before it ended.

- The card's **played position** advances by the ring frames each
  `PCM_IPC_PERIOD` reports played. A driver keeps the ring frames of every
  period it queued, in fill order, and counts a period's frames when the card
  completes it, so the silence that pads a short period is not counted. Frames
  that can no longer be played -- taken by a card that was then stopped, or
  held by a device stream that was dropped -- count as played.
- A stream's **frames played** are its frames before the played position,
  converted to the stream's own rate by the resampler's step. The count is
  exact while at most one gap (the stream ran dry and resumed) lies ahead of
  the card; it never moves back. It is free-running and wraps at 2^32.
- **Latency frames** are the frames written but not yet played, at the
  stream's rate: how long a frame the service takes now waits before the card
  plays it. The client adds what its own ring still holds.

A media player's clock is `played`; a producer that needs to know when a
frame it writes now will be heard adds `latency` and its ring's fill.

#### Card-clocked Rendering

Both client bindings carry a **renderer** (`audio.Renderer` in Zig,
`wasmos_audio_renderer_t` in C): it owns the app loop's `AUDIO_IPC_SPACE`
handler and, on each announcement, asks the stream's fill function for exactly
the frames that fit below the stream's fill target (and in its ring). Anything
with its own timeline -- a synthesizer, a decoder, a game's mixer -- renders
this way, so its production follows the frames the card has played rather than
the app's frame rate, which under emulation is far slower than real time. The
service announces space only after taking data, so the producer renders once
itself after `START`, and again whenever it has data after rendering none. A
loop has one handler per message type: an app with several streams on one loop
adds them all to one renderer.

An app that drains its loop until nothing is queued bounds what its fill
function renders per drain. The service answers each take with another
`AUDIO_IPC_SPACE`, so a source that renders slower than real time keeps the
queue non-empty and the drain never returns to the app. The budget renews once
per turn of the app's own loop, not per tick of its engine, which may sleep
inside one tick (the Doom port's OPL music, `OPL_TURN_BUDGET` in
`examples/c/doom/doom_opl.c`).

---

### Discovery, Devices and Restart

- Drivers are spawned by device-manager rules on the card's PCI identity
  ([Device Manager](16-device-manager-and-bus-enumeration.md)) and register
  class `pcm`. The supervisor restarts them on failure
  ([Drivers and Services](15-drivers-and-services.md)).
- The service registers class `audio`, starts whether or not a card exists,
  and subscribes to class `pcm`. The first `pcm` instance becomes the output.
  With no card, `AUDIO_IPC_OPEN_REQ` fails with `AUDIO.NO_DEVICE`.
- **Driver restart.** When the output's driver ends, the service keeps every
  client stream open, discards the device ring and opens a fresh device
  stream on the next `pcm` instance. Clients see a gap (underruns), not an
  error. The old driver's window on the device ring is detached by the kernel
  when its borrow is revoked. (No test covers this yet: #569.)
- **Device stream lifecycle.** The service opens the device stream (ring,
  `PCM_IPC_OPEN_REQ`) as soon as it adopts a `pcm` provider, starts it when a
  client starts a stream, and stops it after 16 periods with no started client,
  so an idle system takes no period events.

---

### Errors

One error domain, `audio`, serves both protocols:

| Code | Meaning |
|------|---------|
| `NO_DEVICE` | no `pcm` device is present |
| `BAD_DESCRIPTOR` | a descriptor's version, size or field is invalid |
| `UNSUPPORTED_FORMAT` | the sample format, channel count or rate is not supported |
| `BAD_RING` | the ring region is too small or its header does not attach |
| `NO_STREAM` | no stream with that id |
| `NOT_OWNER` | the stream belongs to another endpoint |
| `BAD_STATE` | the request is not valid in the stream's state |
| `BUSY` | the device already has an open stream, or the service has no memory for another client stream |
| `DEVICE_ERROR` | the card refused or failed the operation |
| `BAD_VOLUME` | a volume is outside 0..65536 (Q16) |

### Opcode Allocation

| Subsystem | Range | Endpoint |
|-----------|-------|----------|
| `audio` | `0x1300`-`0x13FF` | the audio service's class endpoint |
| `pcm` | `0x1400`-`0x14FF` | a driver's class endpoint |
| `midi` | `0x1500`-`0x15FF` | the midi service's class endpoint |

All three follow the `REQ = base`, `RESP = base + 0x80`, `ERROR = base + 0xFF`
convention, with notifications at `base + 0x40` (`AUDIO_IPC_SPACE`,
`PCM_IPC_PERIOD`, `MIDI_IPC_END`). A `RESP` carries `arg0 = 0`; an `ERROR` carries the packed
`WASMOS_ERR_AUDIO_*` code, or `WASMOS_ERR_MIDI_*` for `midi`, in `arg0`. `abi/opcodes.yaml` is the authority on the
values.

---

### Drivers

All three are Zig WASM drivers in `src/drivers/sound/`, on the virtio-blk
template: entry `async_initialize`, capabilities from `linker.metadata`
(`dma.buffer`, `irq.route`, `svc.class`, and `mmio.map` or `io.port`), BARs
from `[[regions]]`.

**Bring-up makes no synchronous request.** `prepare` does only local work --
probe the startup arguments, allocate DMA memory, reset the card (which stops
a previous instance's DMA engine, since the kernel's quiesce leaves the card's
own registers as the dead driver left them) -- and sends the `pci` lookup.
Each answer drives the next step from the message loop: interrupt setup
through pci-bus (an MSI-X vector, or the pin routed before pci-bus arms bus
mastering and INTx), the queues, the class registration, readiness. A driver
registers `pcm` only once its card can move data.

- **virtio-snd** reuses the virtio-modern transport (`virtio_modern.zig`,
  `vring.zig`). Control requests (`PCM_INFO`, `PCM_SET_PARAMS`,
  `PCM_PREPARE`, `PCM_START`, `PCM_STOP`, `PCM_RELEASE`) go on the controlq.
  Each period is a txq chain: an xfer header naming the stream, the PCM data,
  then a device-writable status. A used chain is the period event. One MSI-X
  vector serves both queues; without MSI-X the driver takes the pin.
- **AC'97** programs the PCM-out bus master (NABM + 0x10: BDBAR, CIV, LVI, SR,
  PICB, CR) with a 32-entry BDL over its DMA region. It keeps a power-of-two
  number of period buffers and points entry `e` at buffer `e % periods`, so the
  list never changes: LVI runs `periods - 1` entries ahead of CIV, and each
  completion (IOC) refills the buffer just played, which is the one the next
  entry to queue points at. A box reset clears BDBAR, so every start programs
  it again. INTx is armed before the driver registers, so no client reaches a
  card that cannot move data. Reset and unmute go through NAM; PCM-out gain
  `0x0808` is 0 dB (QEMU models that field as linear attenuation and records
  the stream at 0.74 of its level).
- **Intel HDA** (planned, #452; not in the tree yet) is to reset the controller
  (GCTL.CRST), find codecs in STATESTS, and drive CORB/RIRB to walk from the
  audio function group to a DAC and an output pin. It programs one output
  stream descriptor with its own BDL, and the stream's BCIS interrupt is the
  period event.

A driver sets the card's own mixer to unity gain; volume is the service's.

### Implementation

| Piece | Source |
|-------|--------|
| Audio service | `src/services/audio/audio_service.zig`; conversion, resampling and mixing in `mix.zig` |
| Client binding (Zig) | `src/libc/zig/audio.zig`; the ring through `ringbuf.zig` over the `wasmos/ringbuf.h` core |
| Descriptors and constants | `src/drivers/include/wasmos_driver_abi.h` (mirrored in `driver.zig`) |
| `pcm` protocol, driver side | `src/drivers/sound/pcm_server.zig`: descriptor and ring authentication, ownership, the open/start/stop/close sequence, closing for an ended owner; each driver is a `Backend` of it |
| virtio-snd driver | `src/drivers/sound/virtio_snd/`, spawned by the device-manager rule for `1AF4:1059` |
| AC'97 driver | `src/drivers/sound/ac97/`, spawned by the x86_64 rule for `8086:2415` |
| Renderer and requests (C) | `src/libsys/wasm/include/wasmos/audio_client.h`, the C face of `audio.zig` |
| `play` | `src/utils/play/`; picks WAV, MIDI or a decoder by the file's first bytes; `--volume` sets the stream's own volume, the tone and decoded files are rendered on space, and the position is reported before close; ships `/wasmos/system/sounds/tone880.wav` |
| Decoders | `src/libaudiocodec/audiocodec.c` over `libs/stb/stb_vorbis.c` and `libs/dr_libs`; the Zig embedder and binding `zig/audiocodec.zig` |
| Media player | `src/utils/player/player.zig`: a libui window over the audio and midi services, files added through the file chooser (doc 20, "File Chooser") |
| midi service | `src/services/midi/midi_service.zig`; synthesis and sequencing `midi_synth.c` over `libs/tinysoundfont`; allocation `cmem.zig`; math libc's (`-lc`) |
| MIDI clients | `src/libc/zig/midi.zig`, `src/libsys/wasm/include/wasmos/midi_client.h` |
| Doom's sound effects | `examples/c/doom/doom_sound.c`: doomgeneric's `DG_sound_module`, mixing up to 16 channels at 22 050 Hz into one stream through `wasmos/audio_client.h`, rendered on space |
| Doom's music | `examples/c/doom/doom_sound.c`: doomgeneric's `DG_music_module` over the midi service; MUS songs become Standard MIDI Files through the engine's `mus2mid.c` |

- **Whole periods only reach the card.** A driver takes only whole frames
  from the device ring and fills the rest of a short period with silence.
- **A server trusts no id a client names.** The descriptor must be lent by
  the requester (`xfer_buffer_lent_by`). The ring is mapped under the borrow
  the kernel resolves for that requester (`xfer_buffer_lent_borrow`), never the
  `ring_borrow_id` in the descriptor, and its claimed `ring_bytes` is proven by
  reading the buffer's byte at `ring_bytes - 1` (`xfer_buffer_read` refuses a
  range past the real end). Both hops do this (`driver.zig`, `mapLentBuffer`).
  Class events and lookup answers are accepted only from the process
  manager's endpoint.
- **What the service takes, it plays.** It reads from a client ring only the
  input the frames it is mixing consume, never a read-ahead. CLOSE is answered
  at once and the ring window goes with it, but the stream stays in the mix
  until its stage and the resampler's held frame are played out
  (`Converter.flush`), so a client that closes once `read` reaches `write`
  loses nothing.
- **OPEN waits for the device stream.** An OPEN that arrives while the
  service is still finding or opening its device stream is answered when the
  stream is open, or refused with `NO_DEVICE` when it cannot be had.
- **No loop intents on the shared endpoint.** Driver and process-manager
  answers are matched by sender and request id in the message handler, which
  predates loop intents matching on the sender too (#554); either keeps a
  client request on the same endpoint that carries the same id from being
  taken as an answer.
- **Start refill.** Starting a device stream queues every period the device
  ring held; the service refills the ring as soon as the start is answered,
  before the first period comes back.

### Testing

QEMU records what the guest plays: `-audiodev wav,id=snd0,path=<file>,out.frequency=48000`
writes a host WAV file at the canonical rate. That file is the test oracle
(`tests/test_audio_playback.py`, battery `audio`). The test plays a tone with
`play --tone`, the shipped sample WAV (mono 22 050 Hz, so it is converted), and
both at once, then measures each stretch's length, frequency and level and the
mix's two components. Underrun silence is cut out before measuring: under
emulation a period can run dry, which is a timing matter, while a lost or
repeated frame is a content error the length check catches. Host unit tests
(`tests/unit/test_audio_mix.zig`) cover conversion, resampling and mixing.
`tests/test_midi_playback.py` plays `notes.mid` (flute, A4 then A5, half a
second each) through the midi service and checks the recording: 880 Hz takes
over from 440 Hz 500 ms after the song's first sound, each note in tune. Host
unit tests (`tests/unit/test_midi_synth.c`, on TinySoundFont's own test font)
pin event frames, pitch, block-grid determinism, looping and rewinding.
`tests/test_audio_decoders.py` plays one tone per compressed format (Ogg
Vorbis and MP3 committed, 44.1 kHz stereo; FLAC written at build time by
`make_tone_flac.py`, 32 kHz mono) and measures each the same way, and checks
that a file of no known format is refused with `AUDIO_CODEC.UNKNOWN_FORMAT`.
`tests/test_player.py` runs the media player: a two-file playlist plays in
order with no gap -- the recording holds 523 Hz, then 698 Hz, each for
exactly 25 windows of 40 ms -- keys pause, resume, seek and stop a long tone,
a file chosen in the file chooser is added and played, and a MIDI file plays
through the midi service. `tests/test_audio_decoders.py` also plays each
tone again from a start position (`play --start`, a decoder seek) and
measures what is left, and `tests/test_midi_playback.py` plays its song from
500 ms and hears A5 only.
Host unit tests (`tests/unit/test_audiocodec.c`) decode the same tones --
exact length, frequency and level, reads never past what was asked, a seek
continuing at its frame -- and pin the probe and every refusal;
`tests/unit/test_midi_synth.c` checks that a seek replays a song's program
changes without its notes.
`tests/test_doom.py` checks that Doom's attract-mode demo is heard, once per
music backend (`DoomOplSoundTest` with Doom's default device, `DoomSoundTest`
with `-music midi`): the title song plays before the demo's first effect -- the
recording up to the moment the port logs that effect is music only and must be
audible -- and the whole recording holds sound in both channels.

### Music

Compressed audio and scores become PCM above the audio service; the service
only ever sees PCM streams. Two kinds of source exist:

- **Decoders** turn a compressed file (Ogg Vorbis, MP3, FLAC) into PCM. They
  run in the app that plays the file, which streams the decoded frames through
  its own audio stream, rendered on space.
- **Sequencing and synthesis** turn a score into PCM. General MIDI goes to the
  **`midi` service** (class `midi`): a SoundFont synthesizer and a MIDI file
  sequencer, itself an audio-service client with one stream per song. Its
  sequencer advances by the frames it renders, never by wall time, so the
  score keeps time with the card. An app hands it a song in a buffer it owns
  and controls playback (play, stop, pause, resume, loop, volume) by request.
  An app that synthesizes its own way -- Doom's OPL emulation -- renders into
  its own stream like a decoder.

```
 app (decoder, or its own synthesizer) ──── PCM stream ───┐
 app ── song + control ──▶ midi service ── PCM stream ──┤
                                                         ▼
                                                 audio service ──▶ pcm driver
```

Every music source is an ordinary audio-service client: it renders on
`AUDIO_IPC_SPACE`, sets its stream's own volume, and reads `played` for a
position.

#### Decoders

**libaudiocodec** (`src/libaudiocodec`) is the one decoding library every
player links: Ogg Vorbis through stb_vorbis (`libs/stb`), MP3 through dr_mp3
and FLAC through dr_flac (`libs/dr_libs`), all compiled unmodified behind one
interface -- probe, open, rate and channels, read frames, close
(`audiocodec.h`). It decodes into interleaved signed 16-bit frames at the
file's own rate and channel count; the audio service converts them like any
client stream, so a stream outside what a client stream takes (more than two
channels, a rate outside 8000-48000 Hz) is refused at open with
`AUDIO_CODEC.UNSUPPORTED`.

- **The format is the content's, never the name's.** `audiocodec_probe` reads
  a file's first four bytes: `OggS` is Ogg Vorbis, `fLaC` is FLAC, an `ID3`
  tag or an MPEG audio frame sync is MP3. A player checks the formats it
  handles elsewhere first (`RIFF`/`WAVE`, `MThd`).
- **The file is held whole, in place.** The decoders read the compressed data
  from memory and never copy it; the player reads the file with ordinary
  asynchronous reads first and keeps it until the stream is closed. Their
  pull-style read callbacks would otherwise have to block on the filesystem.
- **The library owns no memory and does no I/O.** Allocation is supplied by
  the embedder under `audiocodec_*` names (`zig/audiocodec.zig` for a Zig
  module). The libm functions and `qsort` the decoders call are libc's
  (openlibm and `src/libc/src/qsort.c`, one object each in `libc.a`): a Zig
  embedder links `-lc`, which pulls exactly those objects and none of the C
  allocator. A decoder's
  state is tens of KiB (MP3 about 32 KiB, FLAC about 40 KiB at common block sizes) to a few hundred
  (Vorbis: one arena of just under 256 KiB, doubled while a stream's setup
  needs more, which also keeps its per-packet scratch off a small guest
  stack; its sizes stay below a power of two so an allocator that adds a
  header and rounds up does not double them).
- **An ID3v2 tag is looked past.** It precedes MP3 audio, and some taggers
  put one before FLAC; the probe classifies what follows the tag when it can
  see it, and open always can.
- **Decoding is bounded per announcement.** A player decodes in its fill
  function, so each `AUDIO_IPC_SPACE` decodes only the frames that refill its
  ring -- about one device period -- plus at most one compressed packet.
  A decoder slower than real time therefore falls behind the card (underruns)
  but still returns to its loop after every announcement. On WARP under HVF a
  second of 44.1 kHz stereo costs about 7 ms of CPU (Vorbis), 5 ms (MP3) and
  2 ms (FLAC); under TCG 50-150 ms.
- **Seeking is bounded by the stream, not the distance.**
  `audiocodec_length` reports a stream's frames (Vorbis's last page, FLAC's
  STREAMINFO, MP3's Xing/Info header or a scan of its frame headers) and
  `audiocodec_seek` continues decoding at a frame: Vorbis and FLAC search
  their pages and frames, MP3 builds a 256-entry seek table on its first seek
  (a header scan, no decoding) and decodes at most a few frames from the
  nearest entry. A seek at or past the end leaves the stream ended. Frames
  the stream's ring already holds play first.
- **Errors are `AUDIO_CODEC.*`** (`abi/errors.yaml`): `UNKNOWN_FORMAT`,
  `BAD_STREAM` (headers refused: damaged, truncated or an unsupported variant
  such as Ogg Opus), `NO_MEMORY` (any allocation during open failed, told
  apart from a refusal even where a decoder answers both with NULL),
  `UNSUPPORTED`. Damage past the headers ends
  the stream early; a decoder cannot tell it from the end.

#### The media player

`player` (`src/utils/player`, Zig, a libui window) plays a playlist: a
display (track, format, time, a level visualizer drawn from the frames it
renders), a seek slider, previous / play-pause / stop / next, mute and a
volume slider, the playlist with Add and Remove. Files come from its command
line (the explorer and the desktop start it on a sound file, which its app
manifest claims as a document), from Add, which asks the system
file chooser over the player's window, and play in order without a gap.

- **The same engine as `play`.** A file is read whole through fs-manager
  and played by its first bytes: WAV as it is, Ogg Vorbis, MP3 and FLAC
  through libaudiocodec, each as the player's own stream rendered on space
  (bounded per announcement); MIDI through the midi service.
- **Transport is the services' own.** Pause is the stream's STOP and START
  (the song's PAUSE and RESUME); seek is a decoder or WAV seek (the song's
  SEEK); volume is the stream's or the song's own. The position of PCM is the
  frames handed out less what the ring holds; a song's is asked with
  POSITION on the loop's idle tick, since the player hears no space
  announcements for it.
- **Nothing blocks.** Every request is an intent on the window's loop; the
  services are watched by name, so one that starts later or again is picked
  up. A stream's buffers go only once its CLOSE is answered, with a record of
  their own, so the next track's stream can open meanwhile.

#### The midi service

`src/services/midi` (Zig, class `midi`) plays Standard MIDI Files with the
General MIDI SoundFont at `/wasmos/system/sounds/gm.sf2`. Synthesis and
sequencing are TinySoundFont and TinyMidiLoader (`libs/tinysoundfont`),
wrapped by `midi_synth.c`.

| Opcode | Arguments | Answer |
|--------|-----------|--------|
| `MIDI_IPC_OPEN_REQ` | the file in a client-owned buffer lent READ: `arg0` buffer, `arg1` offset, `arg2` size | `RESP`: `arg1` song id |
| `MIDI_IPC_PLAY_REQ` | `arg0` song | `RESP` once the song's stream runs |
| `MIDI_IPC_STOP_REQ` | `arg0` song | `RESP`; the song is silenced and rewound |
| `MIDI_IPC_PAUSE_REQ` / `MIDI_IPC_RESUME_REQ` | `arg0` song | `RESP` (RESUME once the stream runs again) |
| `MIDI_IPC_LOOP_REQ` | `arg0` song, `arg1` 0 or 1 | `RESP` |
| `MIDI_IPC_VOLUME_REQ` | `arg0` song, `arg1` 0..65536 (Q16) | `RESP` |
| `MIDI_IPC_CLOSE_REQ` | `arg0` song | `RESP` |
| `MIDI_IPC_SEEK_REQ` | `arg0` song, `arg1` milliseconds from the start | `RESP`; `MIDI.BAD_POSITION` for a negative one |
| `MIDI_IPC_POSITION_REQ` | `arg0` song | `RESP`: `arg1` position, `arg2` length, in milliseconds |
| `MIDI_IPC_END` | service → app, `arg0` song | notification: the song played out and is rewound |

- **The client's buffer is the client's.** OPEN copies the file out of the
  buffer the requester lent (`xfer_buffer_lent_by`) and parses it before it
  answers; nothing of the buffer outlives the request.
- **One stream per song.** PLAY opens an audio stream of the song's own
  (S16LE stereo at 48 kHz, so the audio service never resamples it), primes
  it and starts it. VOLUME is that stream's volume. PAUSE stops the stream
  where it stands, so RESUME continues exactly there, sounding notes
  included. STOP and CLOSE close it; a song whose last voice has ended and
  whose ring the audio service has emptied closes it too and is announced
  with `MIDI_IPC_END`.
- **A seek replays the song without its notes.** SEEK rewinds the song and
  applies every event before the target again except its notes -- program,
  controller and pitch-bend changes take effect, a note that started earlier
  does not sound -- so the song continues as it would have from there. What
  the stream's ring holds plays first; a playing song renders from the new
  position at once. POSITION is the song's frame less what its ring holds
  (the audio service's own latency is not counted); the length is its last
  event.
- **Time is frames rendered.** A song is rendered on `AUDIO_IPC_SPACE`, and an
  event plays on the frame its time names. The synthesizer always runs in
  64-frame blocks on the song's own grid, cut short at an event, whatever the
  request sizes: TinySoundFont advances envelopes per block from the start of
  each render call, so rendering by request size would make the sound depend
  on how it was asked for. Every song shares the font's samples
  (`tsf_copy`) and has its own voices and channels.
- **The SoundFont loads on the first OPEN**, not at boot. TinySoundFont keeps
  every sample as float, so the font costs twice its sample data in memory
  (about 64 MiB for GeneralUser GS); a system that plays no music does not
  pay it. The file is read with STAT, OPEN and 1 MiB READs into one buffer
  lent to fs-manager once. OPENs that arrive meanwhile are answered when it
  has loaded, or refused with `MIDI.NO_SOUNDFONT`.
- **Answers are matched by sender.** The file-system, class-lookup and
  audio-service requests leave from the endpoint that also takes client
  requests, so their answers are matched by sender and request id, never by
  a loop intent.
- **Memory.** `cmem.zig` gives TinySoundFont `malloc` and friends over Zig's
  wasm allocator, which grows linear memory with `memory.grow` only, never
  into the window arena (Memory Management, "Pinned VA Arena"). It rounds a
  large block up to a power of two, and the font file and its float copy are
  live together while the font loads, so the manifest lets the module grow to
  1.5 GiB of address space; only touched pages are committed (about 450 MiB
  for FluidR3_GM).

The SoundFont is a build choice (menu "Audio"): GeneralUser GS (default, about
30 MB), TimGM6mb (6 MB, GPL-2.0), FluidR3_GM (148 MB, MIT; guest RAM then
defaults to 1 GiB) or none. `scripts/fetch_soundfont.py` downloads it pinned by
URL and SHA-256, caches it in `.cache/soundfonts`, and the build installs it
with its license as `gm.sf2.license`.

Errors are the `midi` domain: `NO_SOUNDFONT`, `BAD_BUFFER`, `BAD_SONG`,
`NO_SONG`, `NOT_OWNER`, `BAD_STATE` (a lifecycle request while the song's
stream is opening or starting), `BAD_VOLUME`, `BAD_POSITION`,
`NO_MEMORY`, `NO_AUDIO`.

Clients: `src/libc/zig/midi.zig` (which also looks up the class as a request on
the caller's loop) and `wasmos/midi_client.h`. `play file.mid` hands a file
that starts `MThd` to the service and exits at its end.

**Doom** chooses its music backend by its music device, as chocolate-doom
does: the Sound Blaster and AdLib play through **OPL emulation**, the General
MIDI devices through the midi service, and any other device plays no music.
doomgeneric compiles the engine's config load out, so the device is
`snd_musicdevice`'s default, the Sound Blaster, unless the port's argument
`-music opl` or `-music midi` names one for the run. Both backends play only
while Doom's own effects stream runs.

- **OPL.** chocolate-doom's OPL music driver (`i_oplmusic.c`, with its MIDI
  file reader and OPL callback queue, `libs/chocolate-doom`) plays each song
  with the WAD's GENMIDI instruments, as DMX did on the card, by writing OPL
  registers on a clock of scheduled callbacks. `examples/c/doom/doom_opl.c` is
  the OPL library beneath it: a Nuked-OPL3 emulator (`libs/nuked-opl3`)
  rendering into a stream of its own (S16LE stereo at 48 kHz), opened on the
  audio service once the effects stream runs. **Time is frames rendered**: each
  render on `AUDIO_IPC_SPACE` generates samples up to the next callback,
  advances the clock by the frames generated and runs what came due, so the
  music keeps time with the card and stands still until the stream runs.
  Callbacks run on the port's loop like the engine's own calls, so the
  library's locks exclude nothing. Rendering is bounded per turn of the port's loop (200 ms
  of music, renewed each time the game hands the loop a turn: every tick and
  every sleep, including those inside a screen wipe): where the emulator runs
  slower than real time, space announcements would otherwise arrive faster
  than their renders finish, and the loop, which drains its queue before the
  game runs again, would never return to the game. Past the budget an
  announcement renders nothing and the card plays silence until the next
  turn. The driver hands each song to its MIDI reader through a file in
  `/tmp` (created at boot by `sysinit.rc`), with stdio on the game loop.
  Nuked-OPL3 costs about 70 ms of CPU per second of music on WARP (Apple
  M-series, HVF).
- **The midi service.** The port's music module is a client whose engine calls
  do not map one to one onto requests: Doom registers, plays, stops and
  unregisters songs in bursts, and nothing may wait. It records what the
  engine wants (song, playing, looping, paused, volume) and sends the one
  request that brings the service's state closer, as an intent on the port's
  loop, the next from that request's answer; a burst collapses into the
  requests its end state needs. A MUS song becomes a Standard MIDI File through
  the engine's own `mus2mid.c`. A song is opened only once the effects stream
  runs, so a machine without a sound card never makes the service load its
  SoundFont. A request that cannot be sent -- usually because the service's
  queue is full (`IPC_ERR_FULL`) -- is derived again on the next engine frame.
  Without the service or a SoundFont, the first refusal is logged and the game
  plays on without music.

### Guardrails

- The client of each hop owns that hop's ring; the server maps it borrowed.
- Samples travel in rings, never in IPC messages.
- Drivers see only the canonical format; conversion and mixing are the
  service's.
- The card's period events drive everything; nothing busy-waits or polls.
- Sources with a timeline render on `AUDIO_IPC_SPACE`, never per app frame or
  by a timer.
- A ring dies with its owner; a producer that needs its tail played waits for
  `read == write`.
