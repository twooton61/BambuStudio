# Linux filament import CLI

Run a Studio build with the filament import service and sign in. Use one Studio instance per data directory and point the CLI at that same directory. The CLI defaults to the Stable directory and accepts `--datadir` for a custom directory.

```sh
scripts/bambu-studioctl filament context
scripts/bambu-studioctl filament spools
scripts/bambu-studioctl filament spools --offset 20
```

Use the spool's exact cloud ID and copy its brand, material type, and color code from the inventory result. The spool must be unloaded. The printer and family fields take exact saved preset names. The filament and process fields accept JSON objects or paths relative to the manifest. Supply weights to verify them against the inventory. The example ID and color below stand in for values from your inventory.

```json
{
  "printer_preset": "Bambu Lab X1 Carbon 0.4 nozzle",
  "family_preset": "Elegoo PLA Standard @Bambu Lab X1 Carbon 0.4 nozzle",
  "filament": "Elegoo PLA Standard @Bambu Lab X1 Carbon 0.4 nozzle.json",
  "process": "0.20mm Elegoo PLA Standard @BBL X1C.json",
  "spool": {
    "id": "123456",
    "brand": "Elegoo",
    "material_type": "PLA",
    "color_code": "#69E21B",
    "remaining_g": 1000,
    "total_g": 1000
  },
  "note": "Neon Green - B0D41XWL3S"
}
```

```sh
scripts/bambu-studioctl filament import --dry-run import.json
scripts/bambu-studioctl filament import --apply PLAN_ID
scripts/bambu-studioctl filament status PLAN_ID
```

Review the spool ID, preset names and patch in the dry-run result. Plans expire after ten minutes. Apply runs while the Filament Manager tab and modal dialogs are closed so a form can't submit a stale edit. This version supports an existing custom family and an existing spool. It can install missing compatible presets and reuse identical presets. An existing preset with different settings is a conflict.

The result reports local preset persistence, preset cloud sync, cloud inventory read-back, and the local slicer link. The command updates the exact spool by ID and leaves weight, printer selection, and AMS alone. The local slicer link is saved after cloud read-back. Preset cloud sync follows Studio's existing preference. A result of `synced` reflects Studio's recorded sync acknowledgment.

Exit codes are 0 for a completed action or ready plan, 2 for a rejected request, 3 for a partial or interrupted apply, and 4 for a pending operation. `--json` emits compact JSON. `--wait-seconds 0` returns immediately with the operation ID. Use `status` after a timeout. If the update outcome is unknown, get a fresh dry run before applying again. Its inventory query can show that the first update already went through.

The socket is private to the current Linux user under `$XDG_RUNTIME_DIR`. The command needs the running Studio and its signed-in network plugin. It does not start Studio, sign in, or mount a spool.

## Integration test

With Xvfb and the fork's build dependencies available, run the test in a fresh network namespace. It starts its own Studio with scratch data and a fake account and inventory.

```sh
unshare -Urn dbus-run-session -- python3 tests/fila_manager/filament_import_integration.py \
  --studio build/src/bambu-studio
```
