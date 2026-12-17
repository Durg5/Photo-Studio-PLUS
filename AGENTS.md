# Agent Instructions — Photo Studio PLUS (Ground-Up VISE Rewrite)

Read this file and (if present locally) `LOCAL-CONTEXT.local.md` before writing code, committing, or pushing.

## 1. Project Identity & Stack
- **Plugin Name:** `Photo-Studio-PLUS` (`.asi` plugin for VISE + optional `.luau` extensions)
- **Primary Stack:** C++20 / CMake (`vise::sdk_cpp`, VISE C ABI 1.7) + Luau UI/scripting
- **Design Goal:** 100% native look and feel — integrate into the game's own UI framework, pause menu, native markers, and native post-processing stacks instead of drawing external debug overlays.

## 2. Remotes & Publishing

This repository is mirrored to two remotes. Their names, URLs, the one-time wipe procedure
and the post-commit auto-push hook are described in the local, gitignored
`LOCAL-CONTEXT.local.md`. Never push without the maintainer's go-ahead. To commit without
the auto-push:
```powershell
$env:SKIP_AUTO_SYNC="1"; git commit -m "wip"; Remove-Item Env:SKIP_AUTO_SYNC
```

## 3. Repository Hygiene Policy (Strictly Enforced)
Keep all tracked files, code, comments, commit messages, docs, and scripts strictly clean of:
- Third-party company, studio, franchise, title, engine, or proprietary console SDK/codename strings.
- Specific host runner names or version/build signatures in public prose/docs.
- Reverse-engineering dumps, raw address tables, symbol logs, or personal drive paths (`H:\...`). Those belong exclusively in the local gitignored context workspace, never in this repository.

## 4. Build & Stage (the normal loop)

A build is not finished until the binary is where the runner loads it.

```powershell
# configure + build + stage, one command
scripts/build.ps1                       # msvc, RelWithDebInfo (defaults)
scripts/build.ps1 -Toolchain clang-cl -Config Debug
scripts/build.ps1 -NoStage              # build only
scripts/stage.ps1                       # stage an existing build again
```

`stage.ps1` copies `PhotoStudioPlus.asi` into the runner's plugin folder and:

- keeps the build it replaces as `PhotoStudioPlus.asi.bak-<stamp>` beside it (last 5 kept),
- deletes the runner's hot-reload copy (`plugins/.vise-hot/PhotoStudioPlus*.asi`) so the plugin watcher rebuilds that copy from the new file instead of loading the old one,
- prints the staged size and SHA-256 and fails if it does not match the build output.

The destination is machine-specific and never enters the repository: it comes from
`PSP_STAGE_DIR`, or from the gitignored `stage.local.txt` (one line, the plugin folder).
With neither set, `stage.ps1` warns and does nothing.

Never hand-copy the artifact, and never stage from `out/` or any stale folder — always from
`build/<toolchain>/modules/<config>/`.

