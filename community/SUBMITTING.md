# Submitting rvbbit to DuckDB community extensions

DuckDB accepted rvbbit. [duckdb/community-extensions#3887](https://github.com/duckdb/community-extensions/pull/3887) was merged on 2026-12-06 at 14:29:47 UTC by sebastiaan-dev. The listing is https://duckdb.org/community_extensions/extensions/rvbbit.

The published `repo.ref` is `1b86326e97c112dd43283fe099d6dd50369755f6`, set by the follow-up [duckdb/community-extensions#3918](https://github.com/duckdb/community-extensions/pull/3918), which merged on 2026-12-08 at 14:55:34 UTC. A DuckDB 2.0.1 build installs that package with:

```sql
INSTALL rvbbit FROM community;
LOAD rvbbit;
SELECT rvbbit.version();
```

That published package includes `explain_cost` and the `ESTIMATE` grammar, and MCP over HTTP and SSE on Windows. On Windows, stdio MCP still raises and says to use http or sse. This file is the checklist for that submission. Nothing here forks or writes to `duckdb/community-extensions`.

## What community-extensions builds today

Checked against `duckdb/community-extensions` `main` in December 2026:

- Stable DuckDB is **v2.0.1**, commit `8d78114e90a53823803660bf821f6073ac87da8c`.
- CI tools ref is **`v2.0-cyanoptera`**.
- The reusable workflow is `duckdb/extension-ci-tools/.github/workflows/_extension_distribution.yml@v2.0-cyanoptera`.
- vcpkg commit for 2.0.1 is `cd61e1e26a038e82d6550a3ebbe0fbbfe7da78e3` (release 2026.06.24). This repo's `vcpkg.json` uses that baseline and depends on `curl[ssl,http2]`.
- `reduced_ci_mode: auto` builds the full non-opt-in matrix on a push to `main`, and a smaller matrix on a pull request. This repo's distribution workflow sets `disabled` so every claimed platform runs on both.
- Default platforms, before exclusions: `linux_amd64`, `linux_arm64`, `osx_arm64`, `windows_amd64`, `windows_amd64_mingw`, `wasm_mvp`, `wasm_eh`, `wasm_threads`.
- Opt-in unless listed: `osx_amd64`, `linux_amd64_musl`, `linux_arm64_musl`, `windows_arm64`.
- The name `rvbbit` is the accepted community extension: https://duckdb.org/community_extensions/extensions/rvbbit. It is not an extension in `duckdb/duckdb`.

## Claimed and excluded platforms

These rows describe `community/description.yml` in this repository, which is the pin DuckDB published.

| Platform | Claim | Why |
|---|---|---|
| `linux_amd64` | included | Default. libcurl HTTP, POSIX MCP stdio. |
| `linux_arm64` | included | Default. Same code path. Community CI does not run the test phase for this arch. |
| `osx_arm64` | included | Default. |
| `osx_amd64` | included | Opt-in in the matrix. `opt_in_platforms` requests it. |
| `windows_amd64` | included | Default MSVC build. OpenRouter HTTP and MCP over HTTP and SSE use libcurl. stdio MCP raises: it is not supported on Windows yet; use http or sse. |
| `windows_amd64_mingw` | excluded | Second Windows toolchain. The claimed Windows build is MSVC `windows_amd64`. |
| `wasm_mvp`, `wasm_eh`, `wasm_threads` | excluded | libcurl is not linked for emscripten. `__EMSCRIPTEN__` already raises instead of posting. A stub binary would still have no OpenRouter or MCP transport. |
| musl and `windows_arm64` | not claimed | They stay opt-in. They are not excluded and not requested. |

## Green distribution commit

`community/description.yml` in this repository sets `repo.ref` to `1b86326e97c112dd43283fe099d6dd50369755f6`. DuckDB published the same ref.

Community distribution run: https://github.com/ryrobes/rvbbitduck/actions/runs/47720240051

Linux CI on the same commit: https://github.com/ryrobes/rvbbitduck/actions/runs/47720239565

| Platform | Result |
|---|---|
| `linux_amd64` | success, including tests |
| `linux_arm64` | success. Community CI does not run the test phase for this arch. |
| `osx_arm64` | success, including tests |
| `osx_amd64` | success. This arch is cross-compiled; tests run on `osx_arm64`. |
| `windows_amd64` | success, including tests. `test/sql/mcp_http.test` ran; the only skips were `require vss` and `require notwindows`. |
| `wasm_mvp`, `wasm_eh`, `wasm_threads`, `windows_amd64_mingw` | skipped. They are excluded. |

A later commit that only changes `community/` or markdown does not start a new distribution build. Do not point `repo.ref` at that commit.

## The community-extensions pull request

[duckdb/community-extensions#3887](https://github.com/duckdb/community-extensions/pull/3887) merged on 2026-12-06 at 14:29:47 UTC. The descriptor DuckDB first published pinned `cb7b21279df4f1cb7fe66c4ad1b6f18274402bde`. The follow-up [duckdb/community-extensions#3918](https://github.com/duckdb/community-extensions/pull/3918) merged on 2026-12-08 at 14:55:34 UTC and moved it to `1b86326e97c112dd43283fe099d6dd50369755f6`. The steps below are the checklist that prepared the submission.

1. Fork `duckdb/community-extensions` and branch from `main`.
2. Copy `community/description.yml` to `extensions/rvbbit/description.yml`. The directory name must equal `extension.name`.
3. The PR diff should be that one file.
4. The pull request was opened against `duckdb/community-extensions` `main` and is merged: https://github.com/duckdb/community-extensions/pull/3887

Title:

```text
Add the rvbbit community extension
```

Draft body for the descriptor (`1b86326e97c112dd43283fe099d6dd50369755f6`), which is now the published pin, so this text describes the package `INSTALL rvbbit FROM community` serves:

```text
Add `rvbbit` for DuckDB 2.0.1 (`v2.0-cyanoptera`).

`repo.ref` is `1b86326e97c112dd43283fe099d6dd50369755f6`, whose community distribution run is green on every claimed platform: https://github.com/ryrobes/rvbbitduck/actions/runs/47720240051

Claimed: `linux_amd64`, `linux_arm64`, `osx_arm64`, `osx_amd64` (opt-in), `windows_amd64`.
Excluded: `wasm_mvp`, `wasm_eh`, `wasm_threads` (no libcurl transport), `windows_amd64_mingw` (MSVC `windows_amd64` is the Windows build).

`LOAD rvbbit` does not open a network connection and does not autoload. The hello-world example uses `SET rvbbit_transport = 'mock'` and needs no API key. A live call needs `OPENROUTER_API_KEY` or `CREATE SECRET (TYPE openrouter, ...)`.

`rvbbit.explain_cost` estimates model and MCP calls without running the statement. `ESTIMATE` and `EXPLAIN RVBBIT` are the grammar forms, off until `SET active_grammar_extensions = ['rvbbit']`. A connection failure or a non-retryable 4xx raises. After retries, `truth`, `choose`, and `decide` return NULL.

HTTP is this extension's `vcpkg.json` dependency `curl[ssl,http2]` at the 2.0.1 baseline `cd61e1e26a038e82d6550a3ebbe0fbbfe7da78e3`. No merged vcpkg manifest and no `vcpkg_commit` override.

On Windows, OpenRouter HTTP works, and MCP over HTTP and SSE works. stdio MCP raises at runtime: local stdio servers are not supported on Windows yet; use http or sse. Grammar (`MEANS`, `FROM MCP`) stays off until `SET active_grammar_extensions = ['rvbbit']`.
```

## Review notes that are not blockers for 2.0.1

- `LOAD rvbbit` does not open a socket and does not register autoload. The first live call does.
- The C++ extension API, including `GrammarExtension`, is not stable across DuckDB releases. A later DuckDB version needs the `ref_next` process in community-extensions `UPDATING.md`.
- This repository does not sign extension binaries. Community deploy publishes whatever that pipeline uploads. Unsigned-install policy is DuckDB's, not a key we mint here.
- On this repository's `main`, Windows stdio MCP is a deliberate runtime error, and HTTP and SSE MCP are supported. The published community package is that same pin, so the same applies to it. Do not describe Windows stdio as supported in the community listing.
- MSVC identical-code folding merges functions with the same machine code. DuckDB then treats aggregates with the same callback addresses as one function. `summarize_collection` and `consensus` each touch a distinct volatile so they stay separate. The Windows test on the pinned commit checks both result texts and `max_post_batch() >= 8`.
