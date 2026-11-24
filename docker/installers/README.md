# Required Intel Quartus Prime Lite 17.0.2 Installers

Intel/Altera requires signing in to a free account to download legacy Quartus 17.0 installers.

1. Sign in at the **[Quartus Prime Lite Edition 17.0 for Linux Download Page](https://www.intel.com/content/www/us/en/software-kit/665980/quartus-prime-lite-edition-design-software-version-17-0-for-linux.html)**.
2. Once signed in, download these **three exact files** (~3.7 GB total) into this directory (`docker/installers/`):

| File | Direct Link (Once Signed In) | Official SHA-1 |
| :--- | :--- | :--- |
| `QuartusLiteSetup-17.0.0.595-linux.run` | [Download (~1.9 GB)](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/QuartusLiteSetup-17.0.0.595-linux.run) | `99ccfb15962febceba64de2dc9b28c47e5a3b8df` |
| `cyclonev-17.0.0.595.qdz` | [Download (~1.3 GB)](https://download.altera.com/akdlm/software/acdsinst/17.0std/595/ib_installers/cyclonev-17.0.0.595.qdz) | `2198dedb99866f38d43ff6c029d4bd668e2bbb59` |
| `QuartusSetup-17.0.2.602-linux.run` | [Download (~460 MB)](https://download.altera.com/akdlm/software/acdsinst/17.0std.2/602/update/QuartusSetup-17.0.2.602-linux.run) · [Alt link](https://download.altera.com/software/std/17.0/updates/2/unified/QuartusSetup-17.0.2.602-linux.run) | `cdc0389947ba6d3fb3206ac9840549c9fb38b093` |

3. From the repository root, run `./scripts/build.sh verify-installers` to confirm all three SHA-1 checksums match before running `./scripts/build.sh image`.

## Notes
- These installer binaries are **ignored by `.gitignore`** so they are never accidentally committed to git.
- `docker/Dockerfile` mounts this directory via Docker BuildKit (`--mount=type=bind`), so the ~3.7 GB installer files are **not** stored inside the final Docker image.
- Once the Docker image is built (`./scripts/build.sh image`), you may archive or remove the files in this directory if you need to reclaim disk space on your Linux host.
