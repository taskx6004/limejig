# Public source manifest

Prepared: 2026-07-18

Private source identity (text reference only):

- project: LimeJig V0
- commit: `50d1615f8766ef7c7afc20b8388b80bd5dc6c6c7`
- release baseline: `limejig-v0.1.0-dev20260718-iter8.5`

No private commits, tags, reflogs, alternates, bundles, or Git objects were
copied into this repository.

## Included

- `firmware/rp2040/` source, build metadata, MIT license, and generic pinout
  illustrations;
- `host/` CLI, GUI, runtime, translation, desktop, and kiosk source;
- `policy/` acceptance policy and result schema;
- editable `hardware/kicad/` project files plus `.kicad_sym`, `.kicad_mod`,
  library tables, and review manifests;
- a KiCad-exported schematic PDF and top-side 3D PCB preview under
  `docs/rendered/`; the image is a derived render, not a distributed 3D model;
- two fixed synthetic examples under `examples/test-data/`; and
- public-only root documentation, checks, and GitHub workflow.

The public snapshot is released under the root MIT `LICENSE`; inherited source
notices are retained in place.

## Explicitly excluded

- all private Git history and private repository documentation;
- production DUT records, labels/serials, logs, screenshots, HIL evidence, and
  release bundles;
- `support/`, `images/`, private `doc/`, `plan.md`, `hardware/fab/`, `dist/`,
  `build/`, and recovery captures;
- package source snapshots and captured/vendor `.ko`, `.bin`, `.bit`, `.uf2`,
  `.tar.xz`, `.zip`, `.xlsx`, and similar payloads;
- vendor datasheets, original STEP/WRL/geometry models, and fabrication
  correspondence;
- credentials, SSH material, host/user-specific absolute paths, proxy/network
  state, and machine/package inventory; and
- untracked work from the private repository, including other board-family and
  CM5 recovery work.

## Sanitization changes

- public documentation was written from scratch;
- two FT601 helper self-test identifiers were changed from realistic-looking
  values to `SAMPLE00000001` and `SAMPLE00000002`; and
- the kiosk service working directory was changed from a user home directory to
  `/var/lib/limejig`.
