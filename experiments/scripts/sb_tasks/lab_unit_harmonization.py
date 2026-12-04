"""lab-unit-harmonization: harmonize 62 CKD lab features to US conventional units.

The task names its input under /root/environment/data/, so the inputs are staged
at /spiffs/environment/data/ (ckd_lab_data.csv 1.26 MB, ckd_feature_descriptions.csv);
the output /root/ckd_lab_data_harmonized.csv is /spiffs/ckd_lab_data_harmonized.csv.
The input exceeds the 256 KB storage.read cap and the whole pass takes longer than
one 30 s script run on the device, so the library streams the CSV and checkpoints
(/spiffs/work/lab_harmonize_state.json): the script is run again until it returns
done=true. Ranges and conversion factors come from the skill's own reference table
(reference/ckd_lab_features.md), shipped inside the packaged library."""
import pathlib

SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="1.26 MB csv streamed, resumable over ~3 runs; harmonized csv; verifier checks format and per-feature ranges")
LIBS = ["lab-harmonize"]


def env_files(task_dir):
    env = pathlib.Path(task_dir) / "environment"
    return [(f"environment/data/{p.name}", p.read_bytes())
            for p in sorted((env / "data").iterdir()) if p.is_file()]
