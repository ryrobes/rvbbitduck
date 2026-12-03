# Submitting rvbbit to DuckDB community extensions

Do not open a pull request on `duckdb/community-extensions` until Ryan approves that submission.
This file is the checklist for that later PR. Nothing here forks or writes to that repository.

## What community-extensions builds today

Checked against `duckdb/community-extensions` `main` in December 2026:

- Stable DuckDB is **v2.0.1**, commit `8d78114e90a53823803660bf821f6073ac87da8c`.
- CI tools ref is **`v2.0-cyanoptera`**.
- The reusable workflow is `duckdb/extension-ci-tools/.github/workflows/_extension_distribution.yml@v2.0-cyanoptera`.
- vcpkg commit for 2.0.1 is `cd61e1e26a038e82d6550a3ebbe0fbbfe7da78e3` (release 2026.06.24). This repo's `vcpkg.json` uses that baseline and depends on `curl[ssl,http2]`.
- `reduced_ci_mode: auto` builds the full non-opt-in matrix on a push to `main`, and a smaller matrix on a pull request. This repo's distribution workflow sets `disabled` so every claimed platform runs on both.
- Default platforms, before exclusions: `linux_amd64`, `linux_arm64`, `osx_arm64`, `windows_amd64`, `windows_amd64_mingw`, `wasm_mvp`, `wasm_eh`, `wasm_threads`.
- Opt-in unless listed: `osx_amd64`, `linux_amd64_musl`, `linux_arm64_musl`, `windows_arm64`.
- The name `rvbbit` is not used by an extension in `duckdb/community-extensions` or `duckdb/duckdb`.

## Claimed and excluded platforms

| Platform | Claim | Why |
|---|---|---|
| `linux_amd64` | included | Default. libcurl HTTP, POSIX MCP stdio. |
| `linux_arm64` | included | Default. Same code path. Community CI does not run the test phase for this arch. |
| `osx_arm64` | included | Default. |
| `osx_amd64` | included | Opt-in in the matrix. `opt_in_platforms` requests it. |
| `windows_amd64` | included | Default MSVC build. OpenRouter HTTP uses libcurl. MCP raises: stdio needs POSIX, and the MCP HTTP client is compiled only for POSIX. |
| `windows_amd64_mingw` | excluded | Second Windows toolchain. The claimed Windows build is MSVC `windows_amd64`. |
| `wasm_mvp`, `wasm_eh`, `wasm_threads` | excluded | libcurl is not linked for emscripten. `__EMSCRIPTEN__` already raises instead of posting. A stub binary would still have no OpenRouter or MCP transport. |
| musl and `windows_arm64` | not claimed | They stay opt-in. They are not excluded and not requested. |

## Before opening the community-extensions PR

1. `repo.ref` must be a commit whose community distribution run is green on every claimed platform. `575c26179fa8b31c002a0b1e0e9b61f66086ae2d` and `3fecc6c94a15de83bcd557159ba19e5b589dcbb6` are not that commit: macOS, Windows, and the Linux test phase failed there.
2. After the next distribution run is green, put that SHA in `repo.ref`. A commit that only changes `community/` does not start a new distribution build.
3. Copy `community/description.yml` to `extensions/rvbbit/description.yml` in a fork of `duckdb/community-extensions`. The directory name must be `rvbbit`.
4. Do not change `repo.ref` to a commit that has not passed the distribution workflow.
5. The PR should contain only that descriptor unless DuckDB's review asks for something else.

## Review notes that are not blockers for 2.0.1

- `LOAD rvbbit` does not open a socket and does not register autoload. The first live call does.
- The C++ extension API, including `GrammarExtension`, is not stable across DuckDB releases. A later DuckDB version needs the `ref_next` process in community-extensions `UPDATING.md`.
- This repository does not sign extension binaries. Community deploy publishes whatever that pipeline uploads. Unsigned-install policy is DuckDB's, not a key we mint here.
- Windows MCP is a deliberate runtime error, not a missing compile. Do not describe Windows MCP as supported in the community listing.
