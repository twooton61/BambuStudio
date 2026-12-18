# Linux filament import CLI

`bambu-studioctl` uses the running Bambu Studio when its import socket is available. With Studio closed, it uses the fork's noninteractive entry point, which opens no windows or dialogs. Both use the signed-in account from the selected Studio data directory. The CLI defaults to Stable. Use `--datadir` for other profiles and `--studio` to specify a different fork executable for the noninteractive path.

```sh
bambu-studioctl filament context --json
bambu-studioctl filament spools --json
bambu-studioctl filament spools --offset 20 --json
```

Check the intended account, data directory, and printer. `transport` reports `running` or `headless`. If Studio is starting or an older build holds the data directory, the CLI reports `studio_data_in_use`. Login and network plug-in blockers also return through JSON.

## Register a physical spool

Save a manifest like this one. Generate a UUID once for each physical roll, for example with `python3 -m uuid`, and keep it in that roll's manifest. Use the same key when retrying and a different key for each additional roll, even if the rolls are identical. The weights below are example measurements. Supply the confirmed remaining weight and original net weight in grams, including zero remaining for an empty spool.

```json
{
  "printer_preset": "Bambu Lab X1 Carbon 0.4 nozzle",
  "family_preset": "Example PLA Matte @Bambu Lab X1 Carbon 0.4 nozzle",
  "family": {
    "name": "Example PLA Matte @Bambu Lab X1 Carbon 0.4 nozzle",
    "type": "filament",
    "from": "User",
    "version": "2.9.0.65",
    "inherits": "Generic PLA",
    "filament_settings_id": ["Example PLA Matte @Bambu Lab X1 Carbon 0.4 nozzle"],
    "compatible_printers": ["Bambu Lab X1 Carbon 0.4 nozzle"],
    "filament_vendor": ["Example"],
    "filament_type": ["PLA"]
  },
  "spool": {
    "create_key": "453366e8-4dcf-4de1-bc75-afae93abf568",
    "brand": "Example",
    "series": "Matte",
    "material_type": "PLA",
    "color_code": "#69E21B",
    "diameter_mm": 1.75,
    "remaining_g": 950,
    "total_g": 1000
  },
  "note": "Matte green"
}
```

- `family_preset` is the exact base preset name. For a new family, use `Brand Material Series @Printer Preset` and supply a `family` preset. Studio uses its account-scoped custom family ID convention. If the family definition specifies `inherits`, Studio copies the template settings into an independent base preset. Use a template and overrides validated for the intended filament and printer.
- Omit `family` to use an existing base preset. Omit `filament` to link to that base, or supply a compatible filament preset in the same family. A new variant can inherit the base named in `family_preset`. Use `{"reuse": "Exact user preset name"}` for an existing calibrated variant. The same explicit reuse form is available for user process presets.
- `family`, `filament`, and `process` also accept paths relative to the manifest. Omit `process` when the import does not need one. A supplied definition that differs from a saved preset with the same name reports `preset_conflict`.
- New entries follow Studio's manual inventory schema for single-color 1.75 mm filament. Use an RGB hex code. Put distinguishing roll information in the optional note of up to 200 bytes. The import sends the confirmed net weights and leaves AMS assignment alone.

## Select an existing spool

Use `spools` to find the exact unloaded roll and copy its ID, brand, material type and color. Replace the new-spool block with the existing form below. `remaining_g` and `total_g` are optional checks in this form. The existing-spool flow uses the exact ID and preserves inventory weights.

```json
"spool": {
  "id": "123456",
  "brand": "Example",
  "material_type": "PLA",
  "color_code": "#69E21B"
}
```

## Apply and verify

```sh
bambu-studioctl filament import --dry-run import.json --json
bambu-studioctl filament import --apply PLAN_ID --json
bambu-studioctl filament status PLAN_ID --json
```

Review the dry-run account, printer, family, spool action and preset actions. The plan lasts ten minutes and apply rechecks the records. Filament Manager or a modal can remain open. The plan and result are available through `status` across Studio restarts.

A completed import reports `spool_cloud: verified`, `slicer_link_local: saved` or `reused`, and `slicer_link_usable_for_target: true`. Check each preset's `cloud` result independently. `synced` includes Studio's acknowledged setting ID. The running app reports sync as its normal sync cycle completes. The noninteractive path follows Studio's sync preference and uploads eligible presets used by the import. A cloud name conflict or upload failure is reported on the preset entry.

After a timeout, check `status PLAN_ID`. If registration still needs reconciliation, repeat the dry run with the **same manifest and create key**. The CLI keeps the attempt in the data directory and uses its cloud marker to recover the exact roll if the create response was lost. If the roll is still missing from cloud read-back, the CLI returns `cloud_create_unconfirmed`. Keep that key while investigating. The CLI sends at most one create for the key in that Studio data directory.

Exit codes are 0 for a completed action or ready plan, 2 for a rejected request, 3 for a partial or interrupted apply, and 4 for a pending result. Use `--json` for compact JSON. With the running app, `--wait-seconds 0` returns the operation ID immediately. With Studio closed, the noninteractive process runs for the command's wait budget, with a five-second minimum. `--running-only` limits the client to the running Studio service.

## Integration test

With Xvfb and the fork's build dependencies available, run the integration test in a fresh network namespace. It uses scratch data and a fake account, inventory and preset service. Pass `--xdotool "$(command -v xdotool)"` to also check focus while Preferences is open on the isolated X server.

```sh
unshare -Urn dbus-run-session -- python3 tests/fila_manager/filament_import_integration.py \
  --studio build/src/bambu-studio
```
