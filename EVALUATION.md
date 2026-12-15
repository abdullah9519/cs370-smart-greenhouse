# Evaluation

All results here come from SIMULATED (or REPLAY) data unless a section says
otherwise.

## Limitations

- **Climate faults change only the temperature.** A simulated climate spike
  or drift changes `temp_c` but leaves `rh_pct` at its clean reading
  (`include/sim.h`), so during such a fault the T/RH pair can be mismatched
  in a way a real sensor would not produce. The VPD used by the heat-stress
  and drying checks (`src/analysis/diagnose.c`) can therefore be wrong while
  the fault lasts. See also `docs/ANALYSIS.md` §11.
