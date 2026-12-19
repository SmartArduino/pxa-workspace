# Firmware input acknowledgements and log timing

Firmware input ACKs include these semicolon-separated fields:

```text
event=529;device_us=676885788;log_ms=678430;status=processed
```

`device_us` is the ESP timer in microseconds. `log_ms` is the current 32-bit
millisecond clock used by framed `LOG` records. ESP-IDF's log clock includes
its own startup base and FreeRTOS tick counter; it is not necessarily
`device_us / 1000`. The clocks can have different offsets. Screenshot
completion timestamps remain in the `device_us` domain.

`log_ms` is an optional, backwards-compatible ACK extension. Tools requiring
precise log boundaries must require this field or use a separate observed
application marker. They must not silently substitute `device_us / 1000` when
testing older firmware. For a short test, a log is strictly after a marker when
`0 < ((timestamp_ms - log_ms) & 0xffffffff) < 0x80000000`. A record in the same
millisecond is ambiguous and must not prove subsequent progress. Deduplicate
replayed records by device timestamp and payload, and restrict results to the
intended app and activation.

`status=processed` means that the command executor accepted the command.
For controller input, the board adapter has accepted the state. It does not
prove that the Host, Guest or game logic has consumed it. `INPUT SYNC` orders
commands through that executor; it does not drain the board, Host or Guest
queues. Test controller press/release events in the Guest and actual game
movement/menu response separately. For press duration, distinguish the
requested interval, ACK interval and observed Guest interval.

GameKit 2 stores the latest remote controller state. Two updates arriving
before the next input poll can collapse into one. Hold a press until the
Guest observes it, then release it. Physical input takes priority. Cancelling
remote control restores local input. A native dialog or focus mode can consume
a button before it reaches the Guest.

The main-loop probe refuses to start when any package is active. It checks
device identity and log-clock support before sending interactive input, and
does not stop an existing app during failed preflight cleanup:

```sh
python3 -m unittest discover -s tools/game-perf -p test_main_loop_probe.py -v
python3 host/esp-idf/components/pxadb/tests/test_dual_session.py
```

The second test runs the firmware ACK encoder against two simulated links.
It covers delayed replies, session changes, independent clocks and field limits.
Neither test connects to hardware.
