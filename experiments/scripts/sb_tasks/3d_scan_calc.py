"""3d-scan-calc: 17 KB binary STL (352 triangles) + a Markdown density table.
Inputs are copied as they are (the Dockerfile only copies them to /root/)."""
TASK = "3d-scan-calc"
SPEC = dict(roots=["/root/"], out_dirs=[""],
            note="17 KB binary STL + density table; largest component volume x density -> mass_report.json; verifier recomputes")
LIBS = ["mesh-analysis"]
