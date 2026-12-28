# Contributing & Commit Message Guidelines

This repository follows the standard Linux kernel commit message style
(`Documentation/process/submitting-patches.rst`).

## Commit Message Format

```text
<subsystem>: <concise imperative summary, <= 72 chars, no trailing period>

Explain *why* the change is needed: what broke, what invariant or hardware
constraint caused it, and why this fix is the right approach. Wrap lines at
72 characters. Keep it clear and factual without pasting raw logs.

Signed-off-by: Your Name <your.email@example.com>
```

## Rules

1. **One logical change per commit**: Do not mix unrelated subsystem fixes
   or board configs in the same commit.
2. **Board-agnostic core**: Never add device-specific `#ifdef` guards or
   single-board `of_machine_is_compatible()` checks to shared drivers; use
   Device Tree properties, `oplus,dtsi_no` lookup tables, or
   `OPLUS_FEATURE_*` module selection instead.
3. **No binaries or secrets**: Never commit `.img`, `.ko`, `.dtb`, `.dtbo`,
   `.o`, firmware blobs, absolute host paths, or personal device identifiers.
4. **No porting plans or agent working notes**: Never add or commit porting
   plans, audit reports, implementation proposals, agent handoff docs, or
   temporary bring-up notes into the tracked kernel tree (including
   `Documentation/` or the repository root). Keep them under gitignored
   `out/` (e.g., `out/plans/`) or outside the kernel repository.
