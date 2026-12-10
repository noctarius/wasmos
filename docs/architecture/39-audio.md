## Audio: PCM Playback Service and Sound Drivers

> **Documentation status: Implemented in part.** The audio service, the
> client binding, `play` and the virtio-snd and AC'97 drivers are
> implemented; the Intel HDA driver and capture are proposed. Work is tracked by the issues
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
- **Later:** capture (the same shape with the data direction reversed), more
  than one output device at once.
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
| `AUDIO_IPC_OPEN_REQ` | app → service | descriptor `audio_stream_open_v1_t` | `RESP`: `arg1` stream id, `arg2` period bytes in the stream's format |
| `AUDIO_IPC_START_REQ` | app → service | `arg0` stream id | `RESP` |
| `AUDIO_IPC_STOP_REQ` | app → service | `arg0` stream id | `RESP` |
| `AUDIO_IPC_CLOSE_REQ` | app → service | `arg0` stream id | `RESP` |
| `AUDIO_IPC_SET_VOLUME_REQ` | app → service | `arg0` master volume, 0..65536 (Q16) | `RESP` |
| `AUDIO_IPC_SET_STREAM_VOLUME_REQ` | app → service | `arg0` stream id, `arg1` volume, 0..65536 (Q16) | `RESP` |
| `AUDIO_IPC_POSITION_REQ` | app → service | `arg0` stream id | `RESP`: `arg1` frames played, `arg2` latency frames (see "Position and Latency") |
| `AUDIO_IPC_SPACE` | service → app | `arg0` stream id | notification, no answer |

```c
typedef struct __attribute__((packed)) {
    uint16_t version;          /* AUDIO_STREAM_OPEN_VERSION (1) */
    uint16_t bytes;            /* sizeof(audio_stream_open_v1_t) */
    uint32_t direction;        /* AUDIO_DIR_PLAYBACK */
    uint32_t sample_format;    /* AUDIO_FMT_U8 | AUDIO_FMT_S16LE */
    uint32_t channels;         /* 1 or 2 */
    uint32_t rate;             /* 8000..48000 Hz */
    uint32_t ring_buffer_id;   /* the app-owned stream ring */
    uint32_t ring_borrow_id;   /* the app's grant of it to the service */
    uint32_t ring_bytes;       /* the ring region, header included */
} audio_stream_open_v1_t;
```

A stream belongs to the endpoint that opened it; any other caller is refused,
including for its volume and position.
The service closes every stream of an endpoint whose owner ends.

#### The `pcm` protocol (service ↔ driver)

| Opcode | Direction | Arguments | Answer |
|--------|-----------|-----------|--------|
| `PCM_IPC_OPEN_REQ` | service → driver | descriptor `pcm_stream_open_v1_t` | `RESP`: `arg1` stream id, `arg2` period bytes the device uses |
| `PCM_IPC_START_REQ` | service → driver | `arg0` stream id | `RESP` |
| `PCM_IPC_STOP_REQ` | service → driver | `arg0` stream id | `RESP` |
| `PCM_IPC_CLOSE_REQ` | service → driver | `arg0` stream id | `RESP` |
| `PCM_IPC_PERIOD` | driver → service | `arg0` stream id, `arg1` periods played, `arg2` underruns, `arg3` ring frames played (all free-running) | notification, no answer |

```c
typedef struct __attribute__((packed)) {
    uint16_t version;          /* PCM_STREAM_OPEN_VERSION (1) */
    uint16_t bytes;            /* sizeof(pcm_stream_open_v1_t) */
    uint32_t rate;             /* 48000: the canonical format is the only one */
    uint32_t channels;         /* 2 */
    uint32_t sample_format;    /* AUDIO_FMT_S16LE */
    uint32_t period_bytes;     /* requested; the RESP names the one in force */
    uint32_t periods;          /* periods the driver keeps queued on the device */
    uint32_t ring_buffer_id;   /* the service-owned device ring */
    uint32_t ring_borrow_id;   /* the service's grant of it to the driver */
    uint32_t ring_bytes;       /* the ring region, header included */
} pcm_stream_open_v1_t;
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
  when its borrow is revoked.

---
- **Device stream lifecycle.** The service opens the device stream (ring,
  `PCM_IPC_OPEN_REQ`) as soon as it adopts a `pcm` provider, starts it when a
  client starts a stream, and stops it after 16 periods with no started client,
  so an idle system takes no period events.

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
| `BUSY` | the device already has an open stream |
| `DEVICE_ERROR` | the card refused or failed the operation |
| `BAD_VOLUME` | a volume is outside 0..65536 (Q16) |

### Opcode Allocation

| Subsystem | Range | Endpoint |
|-----------|-------|----------|
| `audio` | `0x1300`-`0x13FF` | the audio service's class endpoint |
| `pcm` | `0x1400`-`0x14FF` | a driver's class endpoint |

Both follow the `REQ = base`, `RESP = base + 0x80`, `ERROR = base + 0xFF`
convention, with notifications at `base + 0x40` (`AUDIO_IPC_SPACE`,
`PCM_IPC_PERIOD`). A `RESP` carries `arg0 = 0`; an `ERROR` carries the packed
`WASMOS_ERR_AUDIO_*` code in `arg0`. `abi/opcodes.yaml` is the authority on the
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
- **Intel HDA** resets the controller (GCTL.CRST), finds codecs in STATESTS,
  and drives CORB/RIRB to walk from the audio function group to a DAC and an
  output pin. It programs one output stream descriptor with its own BDL, and
  the stream's BCIS interrupt is the period event.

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
| `play` | `src/utils/play/`; `--volume` sets the stream's own volume, the tone is rendered on space, and the position is reported before close; ships `/boot/system/sounds/tone880.wav` |
| Doom's sound effects | `examples/c/doom/doom_sound.c`: doomgeneric's `DG_sound_module`, mixing up to 16 channels at 22 050 Hz into one stream through `wasmos/audio_client.h`, rendered on space; music is not played |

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
  answers are matched by sender and request id in the message handler: an
  intent matches by request id alone, and a client request on the same
  endpoint could carry that id.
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
`tests/test_doom.py` (`DoomSoundTest`) checks that Doom's attract-mode demo is
heard: audible sound in both channels of the recording once the port logs its
first effect.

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
