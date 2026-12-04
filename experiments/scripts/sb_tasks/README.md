One module per tier-B SkillsBench task, loaded by skillsbench_run.py.

    TASK = "flood-risk-analysis"          # optional; defaults to file stem with - for _
    SPEC = dict(roots=["/root/"], out_dirs=["output/"], note="...")   # a FEASIBLE entry
    LIBS = ["flood-thresholds"]           # packaged Lua libraries in spiffs_data/skills/
    def env_files(task_dir): ...          # optional: [(rel path under /spiffs, bytes)]
    def verifier_env(workspace): ...      # optional: extra env vars for the verifier
    def verifier_cwd(workspace): ...      # optional: the verifier's working directory (default: its own dir)
    OUTPUTS = ["report.json"]             # optional: root-level outputs to clear before a run, when the
                                          # verifier builds its paths (os.path.join) instead of naming them
    PROMPT_NOTE = "..."                   # optional: environment note appended to the preamble, every arm

Every adaptation of a task to the device is stated here and nowhere else.
