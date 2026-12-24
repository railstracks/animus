# Cortex reference driver: an I2C accelerometer over the node endpoint

A worked example for the cortex I2C stub slice (#394; design in
[`docs/design/cortex.md`](../../docs/design/cortex.md#i2c-stub-slice-394-v051)).
`cortex_driver.py` is the board-side driver. It polls an LSM303D accelerometer
over I2C and streams the readings to an Animus instance, where the `cortex` tool
surfaces them to an agent.

It is the driver that ran the slice's acceptance on 2026-12-22, added here
unchanged.

## What it does

- **Reads the sensor itself.** It opens the I2C bus device (`/dev/i2c-1`,
  address `0x1E`) and checks `WHO_AM_I` before anything else. It never writes
  a sensor configuration register: the accelerometer has to be configured
  beforehand (`CTRL1`), and the driver warns if it finds it powered down.
- **Dials out.** It connects to the instance's node endpoint, `/ws/node`, with
  a node token in the `Authorization: Bearer` header, and registers as a node
  that declares one device.
- **Streams.** One `cortex_reading` frame per sample (10 Hz for 75 s by
  default), a `heartbeat` every 15 seconds, and a pong for every server ping.
- **Declares no tools.** A `tool_call` from the server gets a `tool_result`
  saying so.
- **Stops by itself** when `--duration` is up. It prints one `done:` line with
  its counters and exits 0 only if no frame failed to send.

Python 3 standard library only: nothing to install on the board, and no ARM
build of Animus.

## The reading it sends

An example frame:

```json
{
  "type": "cortex_reading",
  "device": "lsm303d",
  "seq": 4560,
  "timestamp": 1797967904000,
  "values": {"accel_x_mg": -246.4, "accel_y_mg": -944.9, "accel_z_mg": 40.7}
}
```

`seq` starts at 0 and counts frames. `timestamp` is milliseconds since the
epoch. Values are in mg, scaled by the full-scale bits the driver reads from
`CTRL2` when it starts. The device is declared with `stale_after_ms` 2000:
once readings stop, the kernel treats it as stale, never as current.

## Running it

1. Mint a node token on the instance (`POST /api/v1/nodes/tokens`) and put it
   in a file only the driver's user can read. Revoke it when the run is over
   (`DELETE /api/v1/nodes/tokens/{id}`): node tokens do not expire on their
   own.
2. Add `cortex` to the `enabled_tools` of the agent that should read the
   sensor.
3. On the board, with the accelerometer already configured:

   ```sh
   python3 cortex_driver.py --host <instance> --port <port> \
       --token-file node.token --name cortex-rig
   ```

`--rate` and `--duration` set the stream. `--i2c-dev` and `--i2c-addr` move
the sensor, and `--device` names it. `--probe-device` is a shakedown aid that
sends one reading under an id the node did not declare: leave it unset.

## Limits

- **No TLS.** The connection is a plain WebSocket. Run it on a network you
  trust, or put TLS in front of the instance.
- **No reconnect.** If the connection drops, the run ends there. The `done:`
  line shows how far it got.
- **The defaults carry the shakedown's names.** `--name` defaults to
  `cortex-rig-tw394`. Pass your own.

## What was verified

Live on 2026-12-22: 900 seconds at 10 Hz, 8,990 of 8,990 readings delivered,
0 errors. The agent's own reads matched the board's log, and six reads in a
row tracked a shake by hand. The record is in the #394 close-out comment.
