"""exoplanet-detection-period: the orbital period of a transiting planet hidden
under strong rotational modulation in a TESS 2-min light curve.

Input staged unchanged: /spiffs/data/tess_lc.txt (767 KB, 16.7k cadences, over the
256 KB storage.read cap, so the library streams it); output /spiffs/period.txt.
The pipeline (quality filter, outlier rejection, robust local-quadratic flatten,
BLS period search, refinement) needs more than one 30 s script run on the device,
so the library checkpoints in /spiffs/work/transit-search_state.json (budget
measured on the device clock) and the model runs the same script again until
it returns done=true (load, flatten, coarse search, refine)."""
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="767 KB light curve streamed; BLS resumable over a few runs; period.txt; verifier: |P - ref| < 0.01 d")
LIBS = ["transit-search"]
