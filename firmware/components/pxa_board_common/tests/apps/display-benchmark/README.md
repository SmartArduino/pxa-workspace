# LCD transfer benchmark

Build from the project root, using the installed SDK and development signer:

```sh
tools/app.sh build display-benchmark \
  --source-root firmware/components/pxa_board_common/tests/apps \
  --board doit-gamekit-2 --aot-only --output local/app-output/display-test
```

Install the package with PXADB and open the benchmark on the board.
Use a stable device port and check the model and serial before sampling.
With the pattern visible, run the workspace display probe from the project root.

```sh
tools/board.sh benchmark doit-gamekit-2 --port /dev/ttyUSB0 --baud 2000000 \
  --mode display --workload pxa-display-benchmark --warmup 4 --seconds 15 --repeat 3
```

The probe checks the board and records the active package, firmware, frame
counters and memory in the printed artifact directory. It leaves the current
application running. Take screenshots separately after the probe finishes.
See the [measurement guide](../../../../../../docs/zh-CN/boards/performance.md)
for comparisons with a saved baseline.

Both mapped buffers retain a precomputed pattern; only a narrow moving bar is
redrawn on each tick. Red/green/blue/yellow corners expose orientation and wire
byte order. Fullscreen hides system bars so the direct Surface path can run.
The source frame period is 16 ms (up to 62.5 submissions/s); a benchmark reaching
that limit does not establish a higher raw transport ceiling. LCD completions
are neither emulator simulation Hz nor optical panel scan Hz. Observe the
physical screen to assess tearing; a framebuffer screenshot cannot prove its
absence. Keep package identity and source identical for before/after tests.
