# Manual Schematic Signoff Checklist

Use this checklist when the standalone human-maintained schematic is ready for
V0 release or a later V0.x revision baseline.

V0 status: the manual schematic and PCB are accepted as the first V0 baseline.
Use this checklist for any later V0.x revision.

## Required Gate

- Freeze the manual schematic edits for signoff.
- Freeze the manual PCB edits for signoff when the schematic and layout are
  being closed together.
- Export a fresh manual netlist and ERC report.
- Run PCB DRC and record whether remaining violations are fixes or explicit
  waivers.
- Scan the schematic for newly accepted symbols, footprints, values, net names,
  connector choices, and changed pin semantics.
- Rebuild or update the project-local libraries from the accepted standalone
  state.
- Update placed manual schematic symbols and footprint properties to use the
  rebuilt manual-local library names.
- Re-run ERC, netlist export, and footprint SVG export for touched footprints.

## Library Resolution Gate

The signed-off manual schematic should resolve through these manual-local
libraries unless an external dependency is explicitly documented:

- `manual_power`
- `manual_passives`
- `manual_connectors`
- `MANUAL_CM5`
- `MANUAL_CONNECTORS`
- `MANUAL_GENERATED`
- `MANUAL_MECHANICAL`

Temporary capture references such as `lime_jig_*`, `LIMEJIG_*`, copied vendor
libraries, or unregistered library names are allowed during editing, but they
must be reconciled before signoff.

## V0 Waiver Notes

- CM5 courtyard overlaps from nearby 0201 strap resistors may be waived after
  assembly clearance review.
- USB-over-pogo checks are not V0 gates; the feature is abandoned for this
  revision.
- Automated pre-power rail-signature AFE checks are not V0 gates; manual static
  DUT rail checks happen before fixture fit.
