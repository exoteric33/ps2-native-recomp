# ps22switch: read these before opening large source files

| Note | Read it for |
|---|---|
| [docs/feasibility.md](docs/feasibility.md) | The 18-step plan, owner and verdict per step. Update it when a step gets a result. |
| [docs/vu1-hotspots.md](docs/vu1-hotspots.md) | Vector unit and VIF cost, threading, the vector split, hazard study |
| [docs/ee-codegen.md](docs/ee-codegen.md) | Main CPU translation, float handling, profile-guided build |
| [docs/deko3d-notes.md](docs/deko3d-notes.md) | Renderer state in Ryujinx and on hardware, known limits |

Rules: a number goes in these notes only with how it was measured. Verify every run by looking at its frames, not only its log.
The deko3d renderer (`runtime/src/gs/gpu/deko`) and the patched shader compiler belong to the logging-build work: agree before editing.
