# Notes for coding agents

Skip these when searching or reading; they are large, generated or binary and only fill the context:

- `build/`, `out/`, `dist/`, `cmake-build-*/`, `Testing/`, `.vs/`, `.idea/`: build output, packages, IDE state.
- `tests/fixtures/` (~9 MB of recorded ACC frames): the tests replay them; read the test (`tests/acc_settings_replay_test.cpp`) for the format, or `head` one file if you truly need a sample.
- `assets/helmet/*.png` (~11 MB), `third_party/fonts/`: binary assets.
- `lang/*.ini` other than `_template.ini`: translations of the same strings; open one only for translation work.
- Large vendored headers (`third_party/nvapi/nvapi.h`, `third_party/openxr/include/openxr/openxr.h`) and the largest sources (`src/games/acc/api_focus.cpp`, ~1 MB): search them for the symbol you need and read that range, never the whole file.
