# g80-app-q20

20 Questions for the Genesis G80 "Apps" launcher (`libg80app`, [spec 40](specs/40_q20.md)).

## Building

Clone alongside `g80-platform` (or set `G80_PLATFORM` to its path):

```bash
./build.sh target   # -> build/q20/{app.json,bin/q20,data/q20.db,data/icon.png} + build/q20_tools/q20cli
./build.sh host     # -> build/host/q20/{q20,q20cli,q20cli_O2}
./build.sh all      # both host and target
```

If `g80-platform/build/sdk/libg80app.a` (or `build/host/sdk/libg80app.a`) is missing, `build.sh` invokes `$G80_PLATFORM/build.sh` automatically.

## Testing

```bash
./test.sh                         # full differential test, timings, headless screen tests
./test.sh --quick                 # quick differential test + headless screen tests
python3 tools/q20card/q20_sim.py  # simulated players (win rate, question count, timing)
```

## Releasing

1. Bump [`VERSION`](VERSION) to `X.Y.Z`, commit, tag `vX.Y.Z`, and push the tag:

   ```bash
   git tag vX.Y.Z
   git push origin main vX.Y.Z
   ```

   The release workflow checks that the tag equals `v$(cat VERSION)`, runs `./test.sh` and `./package.sh`, and attaches `dist/q20-X.Y.Z.g80pkg` to the GitHub Release.
2. List the release in `g80-source` with:

   ```bash
   tools/g80source.py add <Release asset URL>
   ```

## Credits

The Python original in [`games/q20`](games/q20) is based on work by Andy Freeland and Dan Levy (MIT, see [`games/q20/LICENSE`](games/q20/LICENSE)).
