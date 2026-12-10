# Test data

Every file here is xz-compressed. `bench/test.py` decompresses the files itself, using Python's `lzma` module. To decompress one by hand, run `xz -dk <file>.xz`.

| File | Contents |
|---|---|
| `bigout.eso.xz` | The full ESO, 526 MB uncompressed: 788 variables at timestep, hourly, daily and monthly frequency, across 2 design days and an annual run period. |
| `bigout.mtr.xz` | The matching meter file. |
| `hourly.eso.xz` | `bigout.eso` cut down to its hourly and monthly variables. Timestep stamps without data are kept, to exercise the skipping of empty rows. |
| `lowfreq.eso.xz` | `bigout.eso` cut down to its daily and monthly variables, so rows start at the daily stamp. |
| `monthly.eso.xz` | `bigout.eso` cut down to its monthly variables, so rows start at the monthly stamp. |
| `1ZoneUncontrolled.eso.xz`, `1ZoneUncontrolled.mtr.xz` | `testfiles/1ZoneUncontrolled.idf` from the EnergyPlus repo, run with `energyplus -D` (design days only) on E+ 26.2. This is the model EnergyPlus PR #11598's `test_readvars.py` uses. |
| `meteronly.mtr.xz` | The same model with `OutputControl:Files,No,Yes,No;` appended, so only an MTR is written. This is the meter-only case from PR #11598. |
| `<name>.ref.csv.xz` | The reference output for `<name>`, from `ReadVarsESO <name>.rvi unlimited`. The ReadVarsESO builds from EnergyPlus 25.1 and 26.2 produce identical output. |

The source model is `ExampleFiles/RefBldgMediumOfficeNew2004_Chicago.idf` from EnergyPlus 26.2, run with the weather file `USA_IL_Chicago-OHare.Intl.AP.725300_TMY3.epw`. Before the run, the model was changed as follows:

- the weather-file run period was turned on;
- the existing `Output:Variable` and `Output:Meter` objects were removed;
- these were added:
  - `Output:Variable,*,...,Timestep` for zone air temperature/humidity/heating/cooling rate, mean radiant temperature, site weather, fan, coil and system node variables;
  - `Hourly` for surface inside and outside face temperatures;
  - `Daily` for zone lights and electric equipment energy;
  - `Monthly` for zone people occupant count;
  - `Output:Meter` for `Electricity:Facility` (Timestep) and `NaturalGas:Facility` (Hourly).
