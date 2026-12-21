# Design: Cortex — Unifying Device & Connection Layer

**Status:** Draft for v0.5 · Direction agreed 2026-11-05 · Pending owner red-line
  I2C stub slice added 2026-12-21: #394 (v0.5.1)
**Depends on:** [Interjection & Device Events](interjection-and-events.md) (hook delivery lane)
**Related:** [Voice](voice.md) (first streaming consumer) · #46 (participants card — "what is present")

---

## Intent

A unifying kernel component that facilitates connection with external devices
and streams, with configurable hooks, invokable through a tool surface for
device registration, hook configuration, queries, and device commands.

The identity worth holding onto: **the cortex is Animus' evented limbic
system.** Not a device bag — the component that turns outside-world signals
into agent-visible events and agent intent into outside-world action. Voice is
its first fully-streaming consumer and its best forcing function: voice
exercises streams, hooks, interjection, and emission all at once.

The destination this serves: Animus installed into a robotic frame, perhaps
powered by a self-contained inference unit — a proper body, not a chat window.
The 0.5 deliverable is a stub shaped by that destination, not the destination.

Protocol note (decided 2026-11-06): the cortex speaks into sessions through
the **same channel-message protocol** the interjection primitive defines — the
cortex is another channel producer, not a parallel event system.

## The four planes

Every device, whatever it is, meets the cortex through the same four planes:

| Plane | Direction | What it is |
|---|---|---|
| **Registration** | owner → cortex | lifecycle: declare device + capability record |
| **Hooks** | device → agent | predicate over an observable; fires as a channel message via the [interjection protocol](interjection-and-events.md) |
| **Commands** | agent → device | actuation: set LED, play frames, start motion |
| **Queries** | agent ← device | current state: coordinates, distance, acceleration |

**Registration is the trust boundary.** A registered actuator is a physical
write path into the world — registration belongs behind the owner approval
surface (same posture as package approval), not free agent self-service.

Capability records are **reconfigurable** (decided 2026-11-06): settings vary
with the environment, and the Animus instance actively curates its cortex
stack post-registration. The trust boundary governs what a registration
*enables* (actuation, events into sessions); within an approved registration,
curation adjusts how devices behave.

**Hot-plug (decided):** capabilities pull **dynamically at cortex
invocation** — the registry is a live view, not a registration-time snapshot.
A vanished device (USB unplugged, Talk call ended) fails loudly at the next
invocation against current reality; stale registry state never commands a
ghost device.

## Three interface archetypes — the answer to "what is and isn't variable"

The component list below spans eight device classes, but only three interface
archetypes. The invariant is *how a device is addressed* (the four planes, the
envelopes, the safety classes); the variable is *what it can do* (declared in
its capability record: observables, units, axes, rates, command set).

### 1. Poll sensors — query + threshold hooks

GPS, distance units, accelerometers. Simple request/response queries, plus
hooks declared as predicates over an observable: **crossing** (geofence enter/
exit), **level** (obstacle within X cm, vibration above g), **delta** (sudden
acceleration change). Predicates carry **debounce/hysteresis parameters** — a
geofence edge must not fire forty events a minute, and neither must a noisy
ultrasonic reading. One predicate vocabulary for all sensors; the device only
supplies observables and units.

### 2. Streams — buffered, backpressured, derived events

Audio input/output, camera. Continuous flows with bounded buffers; the cortex
derives **events** from the flow (an utterance ended, motion began) and exposes
services on top: STT (buffered transcript per [voice](voice.md)), image-model
description of camera stills. Derived events ride the same hook/interjection
lane as sensor thresholds — no bespoke path per stream.

### 3. Actuators — command + feedback, in three layers

Motors, pistons, LED arrays. "What is and isn't variable" bites hardest here:
*"move 50 meters forward"*, *"start and continue walking"*, and *"don't fall
over"* are different **kinds** of thing. Three layers:

| Layer | Example | Owner | Loop rate |
|---|---|---|---|
| **Goal** | "move to GPS X,Y" | cortex supervision; completion event via hook | agent time |
| **Trajectory** | "walk forward 50 m" | FANN or parameterized gait | ~10–50 Hz |
| **Reflex** | "stop at obstacle", "stay upright" | FANN closed loop | servo rate |

The LLM emits goals and trajectories as conditioned tool calls and is **never
in the 50 Hz loop**. Reflexes run below it, continuously, whether or not any
chain is awake.

### FANN policy

FANN is the right tool for trajectory/reflex controllers: tiny nets, C library,
clean fit for the kernel, offline-trainable against recorded sensor traces.
Policy from day one:

- A trained network is a **versioned artifact** — bundle + manifest, content
  hashed, like a package. A gait is inspectable and rollback-able.
- **Retraining is gated** (approval class). An agent must not silently retrain
  a gait mid-walk; swapping controllers is an owner-visible action.
- Verification as part of generation: assemblies prove themselves against
  recorded traces before deployment (the project's own standing rule).
- Prior art: the Midas/Steadyfort FANN work is the in-house reference for
  trace formats and acceptance thresholds (owner pointer, 2026-11-06).

## Component inventory (0.5 landscape, mapped)

| Component | Archetype | Notes |
|---|---|---|
| `camera` | stream | motion hooks; stills → image model (hook service) |
| `audio_input` | stream | sound-detection hooks; buffered STT transcript |
| `audio_output` | stream | frame playback; TTS of phrase + voice |
| `actuators` | actuator | motors (-1.0–1.0 signal), pistons (0/1), servos; FANN layers |
| `gps` | poll | coordinates query; arrival hooks, fuzzy margins (hysteresis) |
| `distance_unit` | poll | ultrasonic reading; proximity threshold hooks |
| `led_array` | actuator | read/set LED states — the trivial actuator, ideal first witness |
| `accelerometer` | poll | current reading; level/delta hooks |

All components are physically on hand for test assemblies. The first assemblies
exist chiefly to read the real component landscape and correct this mapping —
particularly what varies across devices of the same class.

## Safety

Actuators are the first Animus component that **physically breaks things**.
Day-one rules, not later hardening:

1. **Approval-gate class for actuator writes** — the #25/#106 owner-approval
   work is the precedent; goal/trajectory commands carry the risk payload
   ("drive forward 50 m") and can require confirmation, with reflex-scale
   micro-corrections exempt.
2. **Kill-switch** — synchronous, kernel-level, never model-mediated (the
   `priority: "critical"` lane in the interjection doc). Freezes all actuators
   regardless of chain state.
3. **Fail-stopped** — heartbeat watchdog: if the agent session dies or the
   cortex loses supervision, actuators stop. Default state of hardware is
   *stopped*, not *running*.

## Connection mechanisms (decided 2026-11-06: sidecar drivers)

- **Drivers live in sidecar processes** talking to the cortex over a socket
  the kernel can open or accept, local or not — chosen for modularity. Driver
  crashes are contained away from the kernel, drivers are language-free, and
  per-subsystem sidecars fit the ARM deployment story. That socket protocol
  is therefore a first-class interface to spec — and should be the **same
  channel-message protocol** the cortex speaks into sessions (one protocol
  end to end). *(Widened
  2026-12-19 with #394: the decision of 2026-11-06 said "a local socket"; a
  driver on a board that cannot take inbound connections dials out, so the
  socket may be remote.)*
- Host OS devices via USB — enumerated through the host, capability-recorded at
  registration.
- GPIO/I2C outbound — feasibility to be evaluated on the components on hand
  (library choice, permissions). No commitment yet. *(Update 2026-12-19: I2C
  moved into its own slice, #394 — see "I2C stub slice" below. GPIO stays
  here.)*

## Context-card integration

#46 taught the context card to answer *"who is present."* The cortex registry
extends it to *"what is present"* — registered devices surface in the card like
participants (mic, camera, LEDs, motors). One line of unification, cheap, and
it keeps the physical world visible in every thread's context.

## Design constraints carried from the endgame

The robotic-frame destination constrains the stub now:

- Cortex drivers must build and run on **ARM Linux** — no workstation-GPU or
  x86 assumptions in the driver layer.
- Local-model budget is small: STT/TTS local candidates must fit ARM reality
  (or stay cloud services initially); image-model description of stills is
  cloud-side initially.
- Self-contained inference unit = animusd + llama.cpp on the frame's compute;
  the cortex adds no mandatory cloud dependency.

## Stub scope (0.5)

The stub implements exactly two archetypes end to end:

1. **Stream archetype** — the virtual audio devices the voice loop registers
   (mic + speaker), with STT/TTS services. Proves: registration, hooks,
   derived events, interjection delivery, emission.
2. **One cheap real device** — LED array or ultrasonic distance unit — as the
   green witness for the poll/actuator path: register, hook a threshold,
   interject, command a state change, read it back.

Not in the stub: the other device classes, FANN training pipeline (design
only), GPIO/I2C (I2C has its own follow-on slice, #394 in v0.5.1 — see
"I2C stub slice"), Nextcloud (sequenced via #162/#69 behind the webchat voice
loop).

## I2C stub slice (#394, v0.5.1)

A follow-on slice after the 0.5 wrap-up, scoped by the owner on 2026-12-19
in #394 (Cortex I2C stub: sensor driver + kernel seam).

- **I2C only** — no GPIO test devices are on hand; I2C hubs and sensors are.
  GPIO stays where the 0.5 stub left it.
- **Sensor-only.** With no actuator on the bus, the actuator safety rules
  above have nothing to bite on yet and stay design. The one property the
  slice takes from them is honest staleness: a disconnected or silent sensor
  reads as **stale, never as current** — consistent with hot-plug, a vanished
  device fails loudly at the next invocation.
- **Driver (board side):** a small native process that polls an I2C sensor and
  streams values to an Animus instance. The board sits on a home LAN behind
  NAT, so **the driver dials out**. It speaks the protocol directly, so no
  ARM build of Animus is needed.
- **Kernel seam (instance side):** receive the stream and surface values to
  the session and tool layer — the minimal cortex surface, with **no
  sensor-specific logic in the kernel**.
- **Tool surface:** the one `cortex` tool the decisions below lean to,
  starting with `list` (devices, their capability records, connected state
  and `last_seen`) and `read` (latest values).
- **The wire reuses the node endpoint** (decided 2026-12-21). The existing
  node WebSocket path, token and reconnect semantics carry the stream, with
  one new node→server frame for a reading and a kernel-side registry behind
  it: auth, token administration, per-agent gating, disconnect detection and
  `last_seen` already exist there. An endpoint of its own is the cleaner
  surface and was deferred for speed; the cost is that the node protocol no
  longer means "remote tool execution" only. This is in line with the first
  cortex sketch ([ticket 082](../../tickets/082-cortex-peripheral-layer.md)),
  which exposed bodies "as capabilities through the Animus node system".
- **Not in this slice:** threshold hooks over these observables (sequenced
  with the digest bridge, #295), and any actuator path.

### Rig

- **Board:** a spare Raspberry Pi 3 Model B (1 GB) — not the Pi console,
  which stays untouched. Raspberry Pi OS Lite, 64-bit, so the driver is a
  plain aarch64 binary.
- **Bus:** I2C bus 1, Linux `/dev/i2c-1` via the `i2c` group, opened by the
  board-side driver; the kernel never opens the bus. A GrovePi+ hat sits on
  the GPIO header; its ATmega328 is one more device on the bus (`0x04`) that
  is never addressed.
- **First sensor:** an I2C accelerometer + compass (LSM303D at `0x1e`) — it
  streams from power-on, on a bench, at night. The GPS module follows
  second: it needs sky view for a fix and is a deliberately different-shaped
  stream for the seam.
- **A bus scan is not a sensor list** — it lists board electronics as well as
  sensors. The driver's configured address is the sensor.

**Acceptance:** one sensor's values stream end-to-end from the board into a
test instance and the seam surfaces them to the agent; no change to the
existing Pi console.

## Non-goals (for 0.5)

- The full eight-device landscape — stub plus design, not implementation
- Realtime vision (motion + stills description is the 0.5 camera scope)
- RTOS-class hard real-time guarantees (soft real-time loops only)
- Autonomous retraining or self-modifying controllers

## Decisions (owner red-line, 2026-11-06)

- **Driver hosting: sidecars** — modularity; the socket protocol becomes
  first-class, unified with the channel-message protocol into sessions.
- **Capability records: reconfigurable**, environment-dependent; the instance
  actively curates its cortex stack.
- **Hot-plug: dynamic capability pull at cortex invocation** — registry is a
  live view.
- **Hook/rate budgets: configured per device interface** (many hooks ride the
  *current* reading).
- **Tool surface: one cortex tool with subcommands** (api-package style),
  leaning decided — validate with model-reliability tests before committing.

**Amended 2026-12-19 (#394):** the driver-hosting socket is one the kernel
  can open or accept, local or not — the driver dials out from a board behind
  NAT.

**Added 2026-12-21 (#394):** the I2C stub's wire reuses the node endpoint
  (see "I2C stub slice").

## Open questions (remaining)

- GPIO library and permissions — evaluate on the components on hand; I2C on
  the #394 rig is Linux `/dev/i2c-1` via the `i2c` group, opened by the
  board-side driver
- Where sensor calibration lives — board side or nowhere; the kernel carries
  no sensor logic (#394)
- Driver-protocol convergence — the 2026-11-06 intent is one protocol end to
  end (driver socket = channel-message protocol); #394's wire rides the node
  WebSocket frames instead. Converge, or keep two, when an endpoint of its
  own is reconsidered
- Capability record schema — now shaped by the reconfiguration requirement:
  what is fixed at registration vs. curatable afterward
- FANN training harness — experimental; mine the Midas/Steadyfort FANN work
  for trace formats and acceptance thresholds
