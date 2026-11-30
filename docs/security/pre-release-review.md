# Pre-release IP / licence review (S02)

Plan §9 and ADR-18 require this review before the repository is made public. It is split into checks that can be
automated (done, results below) and decisions only the owner can make (open).

- Review date: 2026-11-30
- Repository state: commit `f684e63` plus the S05 baseline work

## 1. Automated checks (done)

| Check | Method | Result |
|---|---|---|
| Secrets in any commit | `git grep` over every revision for private keys, API-key/password assignments, GitHub/AWS token patterns, e-mail addresses | none found |
| Private planning notes | files ever committed matching `開發計畫`, `private/`, `.env`, `*.docx`, `*.pdf` | none; the plan document and `/private/` are git-ignored |
| Model weights and NVIDIA binaries | files ever committed matching `*.gguf`, `*.onnx`, `*.engine`, `*.so`, `*.bin`, `*.img`, `*.dtb`, `*.deb`, `*.ipk`, archives | none |
| Large blobs | any blob > 500 kB in history | none |
| VisionRT (closed) assets | code, models, configs | none. VisionRT is mentioned by name only, as the earlier workload/image in ADR-20, the S01 inventory and the hang write-up |
| Raw experiment data | `docs/experiments/raw/` | device telemetry, llama-bench output, task traces and synthetic events only. LAN addresses (192.168.0.x, RFC 1918) appear in the S01 raw inventory; harmless, but can be redacted if preferred |

## 2. Third-party components

| Component | How it is used | Licence | In this repo? | Obligation |
|---|---|---|---|---|
| llama.cpp (b12843, `918fe468db`) | fetched and built by `recipes-ai/llama-cpp` | MIT | no (recipe only) | none for the recipe; built images carry its licence via Yocto |
| Qwen3-0.6B, Qwen2.5-1.5B-Instruct GGUF | downloaded to the device for experiments | Apache-2.0 | no | document source and sha256 (done in the S03/S04 write-ups) |
| poky / meta-openembedded / meta-tegra / meta-tegra-community | fetched by kas at pinned revisions | MIT (metadata) | no | none |
| pseudo recipe backport | `yocto/meta-edgeagentrt/recipes-devtools/pseudo/` copied from poky scarthgap `1397cd8503` | MIT (OE metadata); pseudo itself is LGPL-2.1, but only its source is fetched and it is built as a host tool | **yes, copied files** | attribution, added to `NOTICE`; the directory README names the origin |
| meta-tegra initrd-flash fix | `yocto/patches/meta-tegra/0001-…patch` (our change to MIT-licensed meta-tegra) | MIT (meta-tegra) / ours | yes | our own patch; fine under MIT |
| NVIDIA L4T / CUDA / cuBLAS | pulled into **built images** by meta-tegra | NVIDIA proprietary licences | no | **do not publish built images or tegraflash bundles**; publish recipes only |
| Python | stdlib only at runtime; `pytest` and `jsonschema` optional for development | PSF / MIT | no | none |

## 3. Owner decisions (answered 2026-11-30)

- [x] **Employer IP and moonlighting rules.** The owner confirms that the hardware and the software are their own,
  and that publishing on GitHub is allowed.
- [x] **Name check for "EdgeAgentRT"** (ADR-17). The owner accepts the name. A quick web search on 2026-11-30 found
  no project or product with this exact name. This was not a formal trademark search. Similar names exist:
  - "Edge-RT" (RTSS 2022 paper);
  - `ddps-lab/EdgeAgent` (research middleware);
  - the `agent-rt` GitHub organisation;
  - generic "Edge Agent" products from GE, AMRC and Apache SeaTunnel.
- [x] **Commit author e-mail.** The owner keeps the current personal address. It will be visible in the history
  once the repository is public.
- [x] **Repository visibility.** Unchanged for now. Making it public is the owner's action in the GitHub
  settings, whenever they choose; the automated checks in section 1 should be re-run first.
- [ ] **Optional: redact LAN addresses** in `docs/experiments/S01-device-inventory-*.txt`. Not required.

## 4. Re-run

Re-run section 1 before every visibility change. The commands are in this file's history; a scripted version
can be added to `tools/` when release preparation starts (M7).
