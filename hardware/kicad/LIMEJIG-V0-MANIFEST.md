# LimeJig V0 KiCad Manifest

This directory is the standalone KiCad source of truth for `LimeJig V0`.

Project files:

- `limejig.kicad_pro`
- `limejig.kicad_sch`
- `limejig.kicad_pcb`

Naming:

- Repository/project name: `limejig`
- Human-facing product name: `LimeJig V0`
- KiCad project basename: `limejig`

Local dependencies:

- Symbols are under `symbols/` and registered by `sym-lib-table`.
- Footprints are under `footprints/` and registered by `fp-lib-table`.
- STEP models referenced by footprints and board placements are stored under
  `footprints/`.
- Datasheets used during review are stored under `datasheets/`.
- KiCad reports and imported evidence are stored under `reports/`.

Release rule:

- Generated archives such as `limejig-v0-kicad.tar.xz` are snapshots made from
  this directory.
- Do not use the old RP2350 workspace or generated archive copies as the editable
  source of truth.
