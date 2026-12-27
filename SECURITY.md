# Security & Privacy

WiiBeam is designed so **no private credentials, API keys, or console keys are ever committed to the repository or bundled inside `wiibeam.wuhb`.**

- **Console keys** (OTP/SEEPROM) are read in memory on the Wii U only and never written to disk or sent over the network.
- **Archive.org credentials** (optional, only if you sign in for restricted collections) are stored solely on your own SD card and sent only to Archive.org.
- **IGDB screenshot index** (`content/screenshots.json`) is generated offline or via GitHub Actions using private repository secrets (`IGDB_CLIENT_ID`, `IGDB_CLIENT_SECRET`). Only public game names and `images.igdb.com` image IDs are committed to the repo.
- **No personal IPs or host paths** are stored in tracked scripts; `send.sh` takes the console IP as an argument or `WIIU_IP` environment variable.

If you discover a security or privacy issue, please open a GitHub issue on the repository (without posting secrets, tokens, or personal credentials).
