#!/usr/bin/env python3
"""Exercise the Linux CLI against a real Studio process and a fake network SDK.

Run in a fresh network namespace. Pass paths to the built Studio and Xvfb.
No signed-in app or account is needed.
"""

import argparse
import json
import os
import subprocess
import time
from pathlib import Path
from tempfile import TemporaryDirectory

REPO = Path(__file__).resolve().parents[2]
CLI = REPO / "scripts/bambu-studioctl"
FAMILY = "Fixture PLA Standard @Bambu Lab X1 Carbon 0.4 nozzle"
FILAMENT_ID = "P1122334"
PRINTER = "Bambu Lab X1 Carbon 0.4 nozzle"
PROCESS = "0.20mm Fixture PLA Standard @BBL X1C"
VARIANT = "Fixture PLA Tuned @Bambu Lab X1 Carbon 0.4 nozzle"
NEW_FAMILY = "Fixture PLA Matte @" + PRINTER
NEW_VARIANT = "Fixture PLA Matte Tuned @" + PRINTER
FRESH_PROCESS = "0.20mm Fixture PLA Matte @BBL X1C"
CREATE_KEY = "435a3305-ae46-4faa-8e78-1d934511684d"
SECOND_KEY = "28dce333-8b26-4e2c-8670-ccb716c31d58"
UNCERTAIN_KEY = "224cdc1b-8283-44c7-90a0-184b87f58056"


def write_json(path, data):
    path.write_text(json.dumps(data), encoding="utf-8")


def run(args, root, runtime):
    data = root / "data"
    cloud = root / "cloud"
    plugins = data / "plugins"
    preset_dir = data / "user/fixture"
    family_path = preset_dir / "filament/base" / f"{FAMILY}.json"
    process_path = preset_dir / "process" / f"{PROCESS}.json"
    for directory in (family_path.parent, process_path.parent, plugins, cloud, runtime):
        directory.mkdir(parents=True, exist_ok=True, mode=0o700)
    config = data / "BambuStudio.conf"
    write_json(config, {
        "app": {"version": "02.09.02.62", "studio_enable_fila_manager": True, "region": "North America",
                "sync_user_preset": False, "sync_system_preset": False, "default_page": "prepare"},
        "firstguide": {"finish": "1"},
        "models": [{"vendor": "BBL", "model": "Bambu Lab X1 Carbon", "nozzle_diameter": "0.4"}],
        "filaments": ["Generic PLA"],
        "presets": {"machine": PRINTER, "process": "0.20mm Standard @BBL X1C", "filaments": ["Generic PLA"]},
    })
    family = {
        "name": FAMILY, "type": "filament", "from": "User", "version": "2.9.0.89",
        "inherits": "", "filament_id": FILAMENT_ID, "filament_settings_id": [FAMILY],
        "compatible_printers": [PRINTER], "filament_type": ["PLA"], "filament_vendor": ["Fixture"],
    }
    write_json(family_path, family)
    inventory = cloud / "inventory.json"
    write_json(inventory, {
        "puts": [], "creates": 0, "settings": {},
        "spools": [
            {"id": i, "filamentVendor": "Fixture", "filamentType": "PLA", "filamentName": "PLA Standard",
             "filamentId": "GFA00", "inPrinter": i == 24, "color": "#69E21B", "netWeight": 1000,
             "totalNetWeight": 1000, "note": ""}
            for i in range(1, 26)
        ],
    })
    build = REPO / "deps/build/destdir/usr/local/include"
    sdk = plugins / "libbambu_networking.so"
    subprocess.run([args.cxx, "-std=c++17", "-shared", "-fPIC", "-I", str(REPO / "src"),
                    "-I", str(build), str(REPO / "tests/fila_manager/filament_import_network.cpp"),
                    "-o", str(sdk)], check=True)
    (plugins / "libBambuSource.so").symlink_to(sdk.name)

    env = dict(os.environ, HOME=str(root), XDG_RUNTIME_DIR=str(runtime), XDG_CONFIG_HOME=str(root / "config"),
               XDG_CACHE_HOME=str(root / "cache"), XDG_DATA_HOME=str(root / "share"),
               BAMBU_FILAMENT_TEST_FIXTURE=str(cloud), GDK_BACKEND="x11", GDK_SCALE="1", LANG="C.UTF-8", LIBGL_ALWAYS_SOFTWARE="1",
               SSL_CERT_FILE=str(REPO / "resources/cert/slicer_base64.cer"))
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DBUS_SESSION_BUS_ADDRESS", None)
    reader, writer = os.pipe()
    xvfb = subprocess.Popen([args.xvfb, "-displayfd", str(writer), "-screen", "0", "1280x800x24",
                             "-nolisten", "tcp"], pass_fds=(writer,), env=env)
    os.close(writer)
    with os.fdopen(reader) as stream:
        display = stream.readline().strip()
    if not display:
        raise RuntimeError("Xvfb did not start")
    env["DISPLAY"] = ":" + display

    def call(*argv, status=None, error=None, running_only=False):
        flags = ["--running-only"] if running_only else []
        result = subprocess.run([str(CLI), "--datadir", str(data), "--studio", args.studio,
                                 *flags, "filament", *argv, "--json"],
                                env=env, capture_output=True, text=True, timeout=40)
        assert result.stdout, result.stderr
        response = json.loads(result.stdout)
        if status is not None:
            assert response["status"] == status, response
        if error is not None:
            assert response.get("error") == error, response
        return response

    def xdotool(*args_for_x11):
        return subprocess.check_output([args.xdotool, *args_for_x11], env=env, text=True, timeout=10).strip()

    def open_preferences(studio):
        candidates = visible_windows(studio)
        # The fixture starts with a single editor window visible.
        assert len(candidates) == 1, [(window, xdotool("getwindowname", window)) for window in candidates]
        main_window = candidates[0]
        xdotool("windowfocus", "--sync", main_window)
        xdotool("mousemove", "--window", main_window, "618", "410", "click", "1")
        xdotool("key", "ctrl+p")
        dialog = xdotool("search", "--sync", "--onlyvisible", "--name", "^Preferences$")
        xdotool("windowfocus", "--sync", dialog)
        xdotool("mousemove", "1279", "799")
        return dialog, xdotool("getwindowfocus"), named_windows(studio)

    def visible_windows(studio):
        return xdotool("search", "--onlyvisible", "--pid", str(studio.pid)).splitlines()

    def named_windows(studio):
        captions = {window: xdotool("getwindowname", window) for window in visible_windows(studio)}
        return {window: caption for window, caption in captions.items() if caption}

    def start():
        studio = subprocess.Popen([args.studio, "--datadir", str(data)], env=env, cwd=root,
                                  stdout=studio_output, stderr=subprocess.STDOUT)
        for _ in range(120):
            if studio.poll() is not None:
                raise RuntimeError(f"Studio exited with {studio.returncode}")
            response = call("context", running_only=True)
            if response["status"] == "complete":
                assert response["account"] == "fixture" and response["prepare_printer_preset"] == PRINTER, response
                assert response["transport"] == "running", response
                return studio
            time.sleep(0.25)
        studio.terminate()
        raise RuntimeError("Studio did not expose the CLI socket")

    def stop(studio):
        studio.terminate()
        try:
            studio.wait(timeout=10)
        except subprocess.TimeoutExpired:
            studio.kill()
            studio.wait()

    manifest = root / "import.json"
    spool = {"id": "25", "brand": "Fixture", "material_type": "PLA",
             "color_code": "#69E21B", "remaining_g": 1000, "total_g": 1000}
    request = {
        "printer_preset": PRINTER, "family_preset": FAMILY, "spool": spool, "filament": family,
        "process": {"name": PROCESS, "type": "process", "from": "User", "version": "2.9.0.89",
                    "print_settings_id": PROCESS, "inherits": "0.20mm Standard @BBL X1C",
                    "compatible_printers": [PRINTER], "outer_wall_speed": "70"},
        "note": "First test note",
    }

    def plan(**overrides):
        write_json(manifest, {**request, **overrides})
        return call("import", "--dry-run", str(manifest))

    def cloud_state():
        return json.loads(inventory.read_text(encoding="utf-8"))

    with (root / "studio.log").open("w") as studio_output:
        studio = None
        try:
            studio = start()
            first = call("spools", status="complete")
            assert len(first["spools"]) == 20 and first["next_offset"] == 20, first
            second = call("spools", "--offset", "20", status="complete")
            assert second["spools"][-1]["id"] == "25" and "next_offset" not in second, second
            loaded = plan(spool={**spool, "id": "24"})
            assert loaded.get("error") == "spool_is_loaded", loaded
            weights = plan(spool={**spool, "remaining_g": 999})
            assert weights.get("error") == "spool_weight_mismatch", weights
            wrong_family = plan(filament={**family, "filament_id": "P0000000"})
            assert wrong_family.get("error", "").startswith("filament_family_mismatch"), wrong_family

            ready = plan()
            assert ready["status"] == "ready", ready
            assert not process_path.exists() and not cloud_state()["puts"]
            plan_id = ready["plan_id"]
            (cloud / "mode").write_text("other-account")
            call("import", "--apply", plan_id, status="failed", error="account_changed")
            (cloud / "mode").write_text("404")
            result = call("import", "--apply", plan_id, status="partial", error="spool_missing")
            assert result["presets"][PROCESS]["local"] == "saved", result
            assert result["slicer_link_local"] == "not_started", result
            assert process_path.exists() and cloud_state()["creates"] == 0
            assert set(json.loads(process_path.read_text())["outer_wall_speed"]) == {"70"}

            retry = plan()
            assert retry["status"] == "ready", retry
            (cloud / "mode").write_text("timeout_after_write")
            result = call("import", "--apply", retry["plan_id"], status="partial", error="cloud_update_unconfirmed")
            assert result["spool_cloud"] == "in_flight_unknown", result

            (cloud / "mode").write_text("")
            retry = plan()
            assert retry["spool_patch"] == {}, retry
            result = call("import", "--apply", retry["plan_id"], status="complete")
            assert result["spool_cloud"] == "verified" and result["slicer_link_local"] == "saved", result
            assert result["slicer_link_usable_for_target"] is True, result
            assert json.loads(config.read_text())["spool_slicer_presets"]["25"] == FAMILY
            state = cloud_state()
            assert state["creates"] == 0 and len(state["puts"]) == 2, state
            for patch in state["puts"]:
                assert patch["id"] == 25 and "netWeight" not in patch and "totalNetWeight" not in patch, patch
            call("import", "--apply", retry["plan_id"], status="complete")
            assert cloud_state() == state

            updated = plan(note="Second test note")
            assert updated["spool_patch"] == {"note": "Second test note"}, updated
            result = call("import", "--apply", updated["plan_id"], status="complete")
            assert result["spool_cloud"] == "verified" and result["slicer_link_local"] == "reused", result
            state = cloud_state()
            assert len(state["puts"]) == 3 and state["spools"][-1]["note"] == "Second test note", state

            variant = {**family, "name": VARIANT, "filament_settings_id": [VARIANT], "inherits": FAMILY}
            modal = open_preferences(studio) if args.xdotool else None
            variant_plan = plan(filament=variant, note="Second test note")
            assert variant_plan["presets"][VARIANT]["local"] == "install", variant_plan
            result = call("import", "--apply", variant_plan["plan_id"], status="complete")
            assert result["presets"][VARIANT]["local"] == "saved", result
            if modal:
                dialog, focus, windows = modal
                assert xdotool("getwindowfocus") == focus
                assert named_windows(studio) == windows, (windows, named_windows(studio))
                assert xdotool("getwindowname", dialog) == "Preferences"
            assert json.loads(config.read_text())["spool_slicer_presets"]["25"] == VARIANT
            assert cloud_state() == state

            stop(studio)
            studio = None
            studio = start()
            call("status", retry["plan_id"], status="complete")
            assert json.loads(config.read_text())["spool_slicer_presets"]["25"] == VARIANT
            existing_variant = plan(filament=variant, note="Second test note")
            assert existing_variant["presets"][VARIANT]["local"] == "reuse", existing_variant
            result = call("import", "--apply", existing_variant["plan_id"], status="complete")
            assert result["slicer_link_local"] == "reused", result
            assert json.loads(config.read_text())["presets"]["machine"] == PRINTER
            assert cloud_state() == state
            assert (cloud / "sessions").read_text().splitlines() == ["display", "display"]

            stop(studio)
            studio = None
            settings = json.loads(config.read_text())
            settings["app"]["sync_user_preset"] = True
            write_json(config, settings)
            (cloud / "mode").write_text("signed-out")
            call("context", status="failed", error="sign_in_required")
            (cloud / "mode").write_text("")
            assert call("context", status="complete")["transport"] == "headless"

            new_family = {**family, "name": NEW_FAMILY, "filament_settings_id": [NEW_FAMILY],
                          "inherits": "Generic PLA"}
            del new_family["filament_id"]
            new_spool = {"create_key": CREATE_KEY, "brand": "Fixture", "material_type": "PLA",
                         "series": "Matte", "color_code": "#123456", "remaining_g": 950,
                         "total_g": 1000, "diameter_mm": 1.75}
            fresh_process = {**request["process"], "name": FRESH_PROCESS, "print_settings_id": FRESH_PROCESS}
            new_variant = {**new_family, "name": NEW_VARIANT, "filament_settings_id": [NEW_VARIANT],
                           "inherits": NEW_FAMILY, "filament_flow_ratio": ["0.96"]}
            new_manifest = {"printer_preset": PRINTER, "family_preset": NEW_FAMILY,
                            "family": new_family, "filament": new_variant,
                            "spool": new_spool, "process": fresh_process,
                            "note": "Fresh fixture roll"}

            def new_plan(request, **expected):
                write_json(manifest, request)
                return call("import", "--dry-run", str(manifest), **expected)

            def verified(result, expected_id, target=NEW_FAMILY):
                assert result.get("status") == "complete" and result["spool_id"] == expected_id, result
                assert result["spool_cloud"] == "verified" and result["slicer_link_usable_for_target"], result
                assert result["slicer_link_local"] in {"saved", "reused"}, result
                assert json.loads(config.read_text())["spool_slicer_presets"][expected_id] == target
                assert result["presets"][target]["cloud"] == "synced", result

            missing = {**new_spool}
            del missing["remaining_g"]
            new_plan({**new_manifest, "spool": missing}, status="failed", error="required_field: remaining_g")
            ready = new_plan(new_manifest, status="ready")
            assert ready["family_action"] == ready["spool_action"] == "create", ready
            assert cloud_state()["creates"] == 0
            fresh = call("import", "--apply", ready["plan_id"], status="complete")
            verified(fresh, "26", target=NEW_VARIANT)
            assert fresh["presets"][NEW_FAMILY]["cloud"] == "synced", fresh
            assert fresh["presets"][FRESH_PROCESS]["cloud"] == "synced", fresh
            family_id = fresh["filament_id"]
            assert family_id != FILAMENT_ID
            installed_root = preset_dir / "filament/base" / f"{NEW_FAMILY}.json"
            assert json.loads(installed_root.read_text())["inherits"] == ""

            calibrated = {**new_family, "filament_flow_ratio": ["0.85"]}
            new_plan({**new_manifest, "family": calibrated}, status="failed",
                     error="preset_conflict: " + NEW_FAMILY)
            reuse = {"printer_preset": PRINTER, "family_preset": NEW_FAMILY,
                     "filament": {"reuse": NEW_FAMILY}, "note": "Second physical roll",
                     "spool": {**new_spool, "create_key": SECOND_KEY, "remaining_g": 0}}
            ready = new_plan(reuse, status="ready")
            assert ready["family_action"] == "reuse" and ready["spool_action"] == "create", ready

            (cloud / "mode").write_text("exit_after_create")
            call("import", "--apply", ready["plan_id"], status="interrupted",
                 error="headless_studio_failed")
            assert cloud_state()["creates"] == 2
            (cloud / "mode").write_text("")
            interrupted = call("status", ready["plan_id"], status="interrupted")
            assert interrupted["spool_cloud"] == "in_flight_unknown"
            retry = new_plan(reuse, status="ready")
            assert retry["spool_action"] == "reuse" and retry["spool_id"] == "27", retry
            verified(call("import", "--apply", retry["plan_id"]), "27")
            verified(call("import", "--apply", retry["plan_id"]), "27")
            retry_again = new_plan(reuse, status="ready")
            verified(call("import", "--apply", retry_again["plan_id"]), "27")
            inventory_state = cloud_state()
            assert inventory_state["creates"] == 2
            assert [(row["id"], row["filamentId"], row["netWeight"], row["note"])
                    for row in inventory_state["spools"][-2:]] == [
                (26, family_id, 950, "Fresh fixture roll"), (27, family_id, 0, "Second physical roll")]
            assert len(inventory_state["settings"]) == 3

            changed = {**reuse, "spool": {**reuse["spool"], "remaining_g": 20}}
            new_plan(changed, status="failed", error="spool_create_key_conflict")

            uncertain = {**reuse, "spool": {**reuse["spool"], "create_key": UNCERTAIN_KEY}}
            ready = new_plan(uncertain, status="ready")
            (cloud / "mode").write_text("timeout_without_create")
            call("import", "--apply", ready["plan_id"], status="partial", error="cloud_create_unconfirmed")
            (cloud / "mode").write_text("")
            new_plan(uncertain, status="failed", error="cloud_create_unconfirmed")
            assert len(cloud_state()["spools"]) == 27 and cloud_state()["creates"] == 3
            assert set((cloud / "sessions").read_text().splitlines()[2:]) == {"headless"}
        finally:
            if studio is not None:
                stop(studio)
            xvfb.terminate()
            xvfb.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--studio", required=True, type=lambda path: str(Path(path).resolve()))
    parser.add_argument("--xvfb", default="Xvfb")
    parser.add_argument("--cxx", default="c++")
    parser.add_argument("--xdotool", help="Exercise an existing modal in the fixture's isolated X server")
    parser.add_argument("--workdir", type=Path, help="Keep the isolated state and log at this new directory")
    args = parser.parse_args()
    # Keep the socket path short even if the requested work directory is deep.
    with TemporaryDirectory(prefix="bsi-") as runtime:
        if args.workdir:
            args.workdir.mkdir(mode=0o700)
            run(args, args.workdir.resolve(), Path(runtime))
        else:
            with TemporaryDirectory(prefix="bambu-import-") as temporary:
                run(args, Path(temporary), Path(runtime))
    print("Filament import integration passed")
