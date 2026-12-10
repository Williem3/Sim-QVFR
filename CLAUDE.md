# Notes for coding agents

Skip these when searching or reading; they are large, generated or binary and only fill the context:

- `build/`, `out/`, `dist/`, `cmake-build-*/`, `Testing/`, `.vs/`, `.idea/`: build output, packages, IDE state.
- `tests/fixtures/` (~9 MB of recorded ACC frames): the tests replay them; read the test (`tests/acc_settings_replay_test.cpp`) for the format, or `head` one file if you truly need a sample.
- `assets/helmet/*.png` (~11 MB), `third_party/fonts/`: binary assets.
- `lang/*.ini` other than `_template.ini`: translations of the same strings; open one only for translation work.
- Large vendored headers (`third_party/nvapi/nvapi.h`, `third_party/openxr/include/openxr/openxr.h`) and the largest sources (`src/games/acc/api_focus.cpp`, ~1 MB): search them for the symbol you need and read that range, never the whole file.

## Worktrees

Every task gets its own git worktree **inside the checkout**, under `.claude/worktrees/` (gitignored):

```
git worktree add .claude/worktrees/<branch-name-with-dashes> -b <branch> development
```

- Never create new folders next to the checkout (in its parent directory) for a worktree, a copy or a build.
- Work, build and run tests from inside that worktree; leave the main checkout's branch alone.
- A fresh worktree has no SDKs: configure CMake with `NGX_SDK_DIR` and `FFX_SDK_DIR` pointing at the existing SDK folders, or DLSS/FSR build as stubs.
- Remove the worktree (`git worktree remove`) once its branch is merged.

## Pushing and pull requests

- Commit locally as often as you like, but do **not** push a feature/bugfix branch until the work is complete.
- Once it is complete: push the branch and open a pull request into `development`. Never push straight to `development` or `main`.
- Work-in-progress that must outlive a cloud session (ephemeral container) is saved as a `.patch` / `git bundle` outside the repo, not pushed.
