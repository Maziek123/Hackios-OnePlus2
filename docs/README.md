# Documents

## Start here

| Read | Why |
|---|---|
| [HANDOVER-IOS15.md](HANDOVER-IOS15.md) | The current state, the rules, every tool, and what is next |
| [SETUP.md](SETUP.md) | Build and boot it yourself |
| [ARCTURUS-PORT.md](ARCTURUS-PORT.md) | The speed work, the graphics problems and their fixes, and the settings to turn each one off |

## For one subject

| Read | Why |
|---|---|
| [IOS15-MILESTONES.md](IOS15-MILESTONES.md) | The order of the port, and what is still to come |
| [IOS15-DRIVERS.md](IOS15-DRIVERS.md) | What can be carried over from the iOS 12 port (Wi-Fi, clock) |
| [HOW-IT-BOOTS.md](HOW-IT-BOOTS.md) | From Qualcomm's bootloader to XNU. Written for iOS 12; the shim is the same |
| [USB-CONSOLE-PLAN.md](USB-CONSOLE-PLAN.md) | The USB console. iOS 15 has stage 1, the live log |
| [RESTORE.md](RESTORE.md) | Put Android back |
| [CREDITS.md](CREDITS.md) | Whose work this builds on |

## From the iOS 12 port

They still explain code that is used here. Their status, commands and some tool names are out of date: the tools they name
that are missing from `tools/` are on the branches `main` and `oldios15`.

| Read | Why |
|---|---|
| [HANDOVER_KNOWLEDGE_BASE.md](HANDOVER_KNOWLEDGE_BASE.md) | Hardware and memory map. Read the note at its top first |
| [AUDIT-2026-11-11.md](AUDIT-2026-11-11.md) | Which of its claims were wrong |
| [GPU-PLAN.md](GPU-PLAN.md), [FABLE-REVIEW.md](FABLE-REVIEW.md) | How the GPU driver came about. Comments in the code point here |
| [OP2_KERNEL_CHANGES.md](OP2_KERNEL_CHANGES.md), [HACKS.md](HACKS.md) | Changes to the iOS 12 kernel and why |
| [FOUNDATION-BENCH.md](FOUNDATION-BENCH.md) | CPU, memory and storage speed, measured |
| [PEER-FINDINGS.md](PEER-FINDINGS.md) | What other iOS-on-Android projects learned |
| [hardware-xnu-boot-verification.md](hardware-xnu-boot-verification.md) | The first XNU boot on this phone |

The milestone reports and finished plans were removed on 14 December 2026. They are on the branch `oldios15`.
