# Notes for agents

- Documentation is in `docs/`. The Nintendo 3DS port is on the `feature/3ds` branch and is described
  in `docs/3ds.md`, including how to build it and how to test on the console.
- The 3DS is tested on real hardware over WiFi with `./scripts/3ds-run.sh` (see "Debugging over
  WiFi" in `docs/3ds.md`). Run it in the background, ask the person to press Y in the Homebrew
  Launcher first, and ask them what they see; frame rates and the debug menu are only on the
  console. Do not ask for the SD card to be removed for a build.
- Commit when a change is confirmed on hardware. Do not push unless asked.
