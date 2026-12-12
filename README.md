# Plugin-port (OpenVSTHost)

An iOS host that runs macOS Apple-Silicon **VST3** plug-ins, in the spirit of Dubspot StudioPort.
iOS forbids JIT, so the plug-in's arm64 Mach-O is loaded by `MachOUserLoader` and executed by a
Unicorn/QEMU **TCI interpreter** (no JIT). `EmulatedVST3Host` drives it through the VST3 COM ABI.

Build: GitHub Actions workflow *Build Unsigned iOS IPA* (macOS runner). Put `.vst3` bundles in
`PluginsToBundle/` to ship them, or import them at runtime through the Files app.

Status: audio + MIDI processing path; no plug-in GUI or parameter exposure yet (see tools/README.md for tests).
