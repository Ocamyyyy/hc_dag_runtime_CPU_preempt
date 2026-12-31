import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys

from local_assets import digest, local_path, records_for, verify


def qha93608_overlay(root,build,output,validation_log):
    executable=build / "formal_joint_board_test"
    if int.from_bytes(executable.read_bytes()[18:20],"little")!=183 or "HC_BUILD_EO_DEVICE:BOOL=ON" not in (build / "CMakeCache.txt").read_text():
        raise ValueError("real AArch64 SDK build required")
    if "100% tests passed, 0 tests failed" not in (root / validation_log).read_text():
        raise ValueError("complete host regression required")
    cpu_report=(root / "build/r25_real_cpu_qemu_verified.log").read_text()
    if cpu_report.count("R25_REAL_CPU_CROSS_CORE_PASS")!=3 or "FAIL:" in cpu_report:
        raise ValueError("real AArch64/QEMU CPU regression required, not only Mock")
    for directory in ("src","include","test","vendor/dagtest/dag"):
        if any(path.stat().st_mtime_ns>executable.stat().st_mtime_ns for path in (root/directory).rglob("*")
               if path.is_file() and path.suffix in (".cpp",".h",".c")):
            raise ValueError("incremental executable predates changed source")
    configuration=json.loads((root/"config/runtime/final_periodic.json").read_text())
    frozen=root/"references/chapter4/r22_qha93608_board_candidate_20261231"
    if digest(frozen/"manifest.json")!=configuration["expected_manifest_sha256"]:
        raise ValueError("frozen identity changed")
    files={"bin/formal_joint_board_test":executable,"bin/fpga_manager_loader":build/"fpga_manager_loader"}
    for name in ("tools/export_runtime_trace.py","tools/check_formal_joint_results.py","tools/compare_frozen_experiment.py",
                 "docs/r25_periodic_commands.md","docs/r25_cpu_mapping_validation.md"):
        files[name]=root/name
    for name in ("r25_ctest.log","r25_cross_build.log","r25_real_cpu_qemu_verified.log","r25_r24_reexport.log",
                 "r25_assets_verify.log","r25_real_preflight_no_bulk_sha.json","r25_focused_repeat.log",
                 "r25_cpu_gcc9_ice.log","r25_real_cpu_qemu_repeat_failure.log"):
        files["validation_reports/"+name]=root/"build"/name
    output.mkdir(parents=True)
    for name,source in files.items():
        target=output/name;target.parent.mkdir(parents=True,exist_ok=True);shutil.copy2(source,target)
    (output/"README.md").write_bytes((root/"docs/r25_periodic_commands.md").read_bytes())
    status=dict(schema="qha93608-incremental-package-v1",source_commit=subprocess.check_output(["git","rev-parse","HEAD"],cwd=root,text=True).strip(),
                mapping_id="4c31c2b7d7e6b532",manifest_sha256=configuration["expected_manifest_sha256"],
                requires_base_package="formal_joint_try9-qha93608-r24.tar.gz",requires_existing_assets=True,
                asset_files_included=False,partial_bins_included=False,firmware_mode="external",
                executable_sha256=digest(executable),MODEL_EXPERIMENT_READY=True,DEPLOYMENT_APPROVED=False,
                duration_ms=300001,planned_jobs=34,planned_nodes=314,board_run_performed=False)
    (output/"PACKAGE_STATUS.json").write_text(json.dumps(status,indent=2)+"\n")
    (output/"SHA256SUMS").write_text("".join(digest(path)+"  "+str(path.relative_to(output))+"\n"
        for path in sorted(output.rglob("*")) if path.is_file() and path!=output/"SHA256SUMS"))
    print(json.dumps(status,indent=2));return 0


def periodic_package(root, build, output, validation_log):
    configuration = json.loads((root / "config/runtime/final_periodic.json").read_text())
    frozen = (root / "config/runtime" / configuration["deployment_package"]).resolve()
    if digest(frozen / "manifest.json") != configuration["expected_manifest_sha256"]:
        raise ValueError("periodic frozen contract pin mismatch")
    executable = build / "formal_joint_board_test"
    header = executable.read_bytes()[:20]
    if int.from_bytes(header[18:20], "little") != 183 or "HC_BUILD_EO_DEVICE:BOOL=ON" not in (build / "CMakeCache.txt").read_text():
        raise ValueError("real AArch64 SDK-enabled runtime required")
    if "100% tests passed, 0 tests failed" not in (root / validation_log).read_text():
        raise ValueError("passing complete software regression required")
    for directory in ("src", "include", "test"):
        if any(path.stat().st_mtime_ns > executable.stat().st_mtime_ns for path in (root / directory).rglob("*")
               if path.is_file() and path.suffix in (".cpp", ".h")):
            raise ValueError("board binary predates source/header")
    catalog = json.loads((root / "config/assets/local_assets.json").read_text())
    records = records_for(catalog, configuration["asset_groups"])
    references = json.loads((root / "config/applications/eo_reference.json").read_text())
    names = {item["path"] for item in records}
    records += [item for item in references["assets"].values() if item["path"] not in names]
    verify(root, records)
    output.mkdir(parents=True)
    files = {item["path"]: local_path(root, item["path"]) for item in records}
    files["bin/formal_joint_board_test"] = executable
    for name in ("config/runtime/final_periodic.json", "config/runtime/measured_three_core.conf",
                 "config/assets/local_assets.json", "config/applications/eo_reference.json",
                 "config/applications/csa/references/manifest.json", "config/hardware/formal_joint_try9.json",
                 "tools/check_formal_joint_results.py", "tools/export_runtime_trace.py", "tools/compare_frozen_experiment.py",
                 "docs/r24_formal_periodic_commands.md", "docs/r24_formal_integration.md", "docs/r24_validation.md"):
        files[name] = root / name
    for path in (root / "references/hardware/dual_model_aba").rglob("*"):
        if path.is_file():
            files[str(path.relative_to(root))] = path
    for path in (root / "vendor/dagtest/lib").glob("*.so*"):
        if path.is_file():
            files["lib/" + path.name] = path
    for path in frozen.rglob("*"):
        if path.is_file():
            files[str(path.relative_to(root))] = path
    for name in ("r24_ctest.log", "r24_frozen_verify.json", "r24_contract_sha_crlf_compatible.log", "r24_frozen_feedback_pytest.log", "r24_cross_verified.log", "r24_compare_fixture_test.log", "r24_repeat.log", "r24_host_build.log"):
        files["validation_reports/" + name] = root / "build" / name
    for name, source in files.items():
        target = output / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    (output / "README.md").write_text((root / "docs/r24_formal_periodic_commands.md").read_text())
    status = dict(schema="formal-periodic-package-v1", source_commit=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip(),
                  mapping_id="4c31c2b7d7e6b532", manifest_sha256=configuration["expected_manifest_sha256"],
                  MODEL_EXPERIMENT_READY=True, DEPLOYMENT_APPROVED=False, deployment_assets_complete=True,
                  duration_ms=300001, planned_jobs=34, planned_nodes=314, requires_resource_model_gap_ack=True,
                  partial_bins_included=False, firmware_mode="external", physical_parallelism_certified=False,
                  executable_sha256=digest(executable), board_run_performed=False, contract_changed=False)
    (output / "PACKAGE_STATUS.json").write_text(json.dumps(status, indent=2)+"\n")
    (output / "SHA256SUMS").write_text("".join(digest(path)+"  "+str(path.relative_to(output))+"\n"
        for path in sorted(output.rglob("*")) if path.is_file() and path != output / "SHA256SUMS"))
    print(json.dumps(status, indent=2))
    return 0


def finite_overlay(root, build, output, validation_log, three_rm=False, final_runtime=False):
    revision = "r22" if final_runtime else "r21" if three_rm else "r20"
    plan = "config/experiments/three_rm_two_jobs.json" if three_rm else "config/experiments/four_rm_two_jobs.json"
    guide = "docs/r22_final_runtime_board_commands.md" if final_runtime else "docs/r21_three_rm_board_commands.md" if three_rm else "docs/r20_finite_rp_handoff.md"
    binary = build / "formal_joint_board_test"
    header = binary.read_bytes()[:20]
    if header[:4] != b"\x7fELF" or int.from_bytes(header[18:20], "little") != 183:
        raise ValueError("finite overlay requires the real AArch64 executable")
    if "HC_BUILD_EO_DEVICE:BOOL=ON" not in (build / "CMakeCache.txt").read_text():
        raise ValueError("finite overlay must link the real EO SDK")
    report = (root / validation_log).read_text()
    if "100% tests passed, 0 tests failed" not in report:
        raise ValueError("complete passing host regression log required")
    symbols = subprocess.check_output(["aarch64-linux-gnu-nm", "-C", str(binary)], text=True)
    for symbol in ("run_formal_experiment(", "dag_dual_rp_prepare_runtime", "dag_nms_phase_hook", "dag_shared_fft_resume"):
        if symbol not in symbols:
            raise ValueError("finite/phased real implementation missing: " + symbol)
    changed = subprocess.check_output(["git", "diff", "--name-only"], cwd=root, text=True).splitlines()
    untracked = subprocess.check_output(["git", "ls-files", "--others", "--exclude-standard"], cwd=root, text=True).splitlines()
    names = changed + untracked
    if not names:
        names = subprocess.check_output(["git", "diff", "--name-only", "HEAD^", "HEAD"], cwd=root, text=True).splitlines()
    sources = {name: digest(root / name) for name in sorted(set(names)) if (root / name).is_file()}
    compiled = [root / name for name in sources if name.startswith(("include/", "src/", "test/", "vendor/")) and
                Path(name).suffix in (".h", ".c", ".cpp")]
    if any(path.stat().st_mtime_ns > binary.stat().st_mtime_ns for path in compiled):
        raise ValueError("board executable is older than a modified source/header")
    output.mkdir(parents=True)
    files = {"bin/formal_joint_board_test": binary,
             "validation_reports/" + revision + "_host_regression.log": root / validation_log}
    if three_rm:
        probe = build / "local_dpr_board_test"
        probe_header = probe.read_bytes()[:20]
        if probe_header[:4] != b"\x7fELF" or int.from_bytes(probe_header[18:20], "little") != 183:
            raise ValueError("local DPR probe must be AArch64")
        probe_sources = [path for path in compiled if not path.relative_to(root).as_posix().startswith("test/") or
                         path.name == "local_dpr_board_test.cpp"]
        if any(path.stat().st_mtime_ns > probe.stat().st_mtime_ns for path in probe_sources):
            raise ValueError("local DPR probe is older than modified native sources")
        files["bin/local_dpr_board_test"] = probe
        files["config/experiments/three_rm_profile.json"] = root / "config/experiments/three_rm_profile.json"
        files["docs/r21_resource_review.md"] = root / "docs/r21_resource_review.md"
        if final_runtime:
            for name in ("config/experiments/three_rm_fft_image_handoff.json", "docs/r22_runtime_implementation.md",
                         "config/hardware/r22_resource_boundary.json"):
                files[name] = root / name
    validation_names = (revision + "_repeat.log", revision + "_cross_build.log", revision + "_cross_final.log",
                 revision + "_host_build.log", revision + "_host_retry.log", revision + "_host_final_build.log",
                 revision + "_vendor_integrity.log", revision + "_host_release.log", revision + "_cross_release.log")
    if final_runtime:
        validation_names = (revision + "_repeat.log", revision + "_vendor_integrity.log",
                            revision + "_host_release.log", revision + "_cross_release.log")
    for name in validation_names:
        if (root / "build" / name).is_file():
            files["validation_reports/" + name] = root / "build" / name
    for name in (plan, "config/runtime/formal_single_job.json",
                 "config/hardware/formal_joint_try9.json", "tools/check_formal_joint_results.py",
                 "tools/export_runtime_trace.py", guide, "docs/chapter453_deployment_commands.md"):
        files[name] = root / name
    for name, source in files.items():
        target = output / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    (output / "README.md").write_text((root / guide).read_text())
    status = dict(schema="formal-finite-incremental-v1", prerequisite="installed r18/r19 SDK/models/reference assets",
                  source_commit=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip(),
                  source_tree_dirty=bool(changed or untracked), source_file_sha256=sources,
                  release_plan_sha256=digest(root / plan),
                  experiment="FINITE_FUNCTIONAL_ONLY_NOT_PERIODIC_RTA_CERTIFIED", expected_jobs=8, expected_nodes=102,
                  device_mode="rp-phased", npu_mode="real", minimum_timeout_ms=420001, default_timeout_ms=600000,
                  checksum_scope="OVERLAY_FILES_ONLY_FULL_ASSETS_REQUIRE_BOARD_PREFLIGHT", contains_firmware=False,
                  contains_models=False, requires_full_power_cycle=True, runtime_board_validated=False,
                  theoretical_safety_certified=False, original_frozen_contract_changed=False)
    if three_rm:
        status.update(functional_profile_sha256=digest(root / "config/experiments/three_rm_profile.json"),
                      mapping_id="r21-three-rm-cpu-m2-soft-rp1-v1", initial_slack_policy="ZERO_WITH_EXISTING_ACTUAL_FEEDBACK_CERTIFICATION",
                      inherited_rta=False, local_dpr_runtime_concurrency_qualified=False,
                      local_dpr_probe_scope="RP0_FFT_TO_NMS_WITH_RP1_SOFT_WRITER_RETAINED_NO_NPU",
                      board_tests_required=True)
    if final_runtime:
        status.update(lease_checkpoint_mode="EXPLICIT_OPT_IN_UNCHANGED_DURABLE_OWNERSHIP_NOT_PROGRESS",
                      matrix_cache_bound_bytes=100663296, directed_handoff_requires_positive_coverage=True,
                      parameter_freeze_complete=False, original_three_RM_profile_changed=False)
    (output / "INCREMENTAL_STATUS.json").write_text(json.dumps(status, indent=2) + "\n")
    (output / ("validation_reports/" + revision + "_source.patch")).write_bytes(subprocess.check_output(["git", "diff"], cwd=root))
    with (output / "SHA256SUMS").open("w") as stream:
        for path in sorted(output.rglob("*")):
            if path.is_file() and path.name != "SHA256SUMS":
                stream.write(digest(path) + "  " + str(path.relative_to(output)) + "\n")
    print(json.dumps(status, indent=2))
    return 0


def hardware_records(manifest):
    if manifest.get("schema") != "formal-pilot-firmware-inventory-v1" or not manifest.get("selection_confirmed"):
        raise ValueError("an explicitly selected matching-shell firmware manifest is required")
    directory = manifest["firmware_directory"]
    files = []
    seen = set()
    capabilities = set()
    for entry in manifest["firmware"]:
        partition, resource, rm = entry["rp_id"], entry["resource_id"], entry["rm"]
        expected = {(0, "FFT"): 100, (0, "NMS"): 101, (0, "Bypass"): 109,
                    (1, "ImageMake"): 201, (1, "Bypass"): 209, (1, "M2"): 200}
        if partition not in (0, 1) or resource != 10 + partition or expected.get((partition, rm)) != entry["configuration_id"]:
            raise ValueError("invalid logical resource/RP/RM/configuration binding")
        if (partition, rm) in capabilities:
            raise ValueError("duplicate RP/RM")
        capabilities.add((partition, rm))
        name = entry["basename"]
        if not name or Path(name).name != name or name in (".", "..") or any(
                character not in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-" for character in name):
            raise ValueError("invalid registered firmware basename")
        if name in seen:
            raise ValueError("duplicate firmware basename")
        seen.add(name)
        files.append(dict(path=str(Path(directory) / name), bytes=entry["bytes"], sha256=entry["sha256"]))
    if not {(0, "FFT"), (0, "NMS"), (0, "Bypass"), (1, "ImageMake"), (1, "Bypass"), (1, "M2")}.issubset(capabilities):
        raise ValueError("all six matching RMs including M2 and both initial Bypass are required")
    return files


def inspect_records(root, records):
    present, missing = [], []
    for entry in records:
        path = local_path(root, entry["path"])
        if path.is_file() and path.stat().st_size == entry["bytes"] and digest(path) == entry["sha256"]:
            present.append(entry)
        else:
            missing.append(entry)
    return present, missing


def main():
    parser = argparse.ArgumentParser(description="Prepare an owner-managed real single-Job package; never accesses board hardware")
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    parser.add_argument("--build", type=Path, default=Path("build/stage8-board-recovered"))
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--hardware-manifest", type=Path, required=True)
    parser.add_argument("--firmware-mode", choices=("external", "bundled"), default="external")
    parser.add_argument("--allow-incomplete", action="store_true", help="make an explicitly INCOMPLETE inspection package if hardware files are absent")
    parser.add_argument("--finite-overlay", action="store_true", help="only update the finite/phased entry; requires existing r18/r19 assets")
    parser.add_argument("--three-rm-overlay", action="store_true", help="r21 derived functional profile, finite plan and local DPR probe; requires existing full assets")
    parser.add_argument("--runtime-final-overlay", action="store_true", help="r22 runtime/IO and directed handoff candidates; does not certify final parameters")
    parser.add_argument("--formal-periodic-package", action="store_true", help="complete QHA93608 runtime, localized contract, models/data and SDK; firmware remains external")
    parser.add_argument("--qha93608-overlay",action="store_true",help="r25 CPU mapping/statistics update, requires the installed r24 full assets")
    parser.add_argument("--validation-log", type=Path, default=Path("build/r20_ctest_final.log"))
    args = parser.parse_args()
    root = args.root.resolve()
    build = (root / args.build).resolve()
    output = (root / args.output).resolve()
    try:
        output.relative_to(root / "build")
        if output.exists():
            raise ValueError("output must be a new directory under build/")
        manifest_path = (root / args.hardware_manifest).resolve()
        manifest_name = str(manifest_path.relative_to(root))
        hardware = json.loads(manifest_path.read_text())
        requirements = hardware_records(hardware)
        if args.qha93608_overlay:
            if args.firmware_mode!="external":raise ValueError("r25 uses existing external firmware")
            return qha93608_overlay(root,build,output,args.validation_log)
        if args.formal_periodic_package:
            if args.firmware_mode != "external":
                raise ValueError("formal periodic package requires user-prepared external firmware")
            return periodic_package(root, build, output, args.validation_log)
        if args.finite_overlay or args.three_rm_overlay or args.runtime_final_overlay:
            if args.firmware_mode != "external":
                raise ValueError("finite overlay uses user-prepared external firmware only")
            return finite_overlay(root, build, output, args.validation_log, args.three_rm_overlay or args.runtime_final_overlay,args.runtime_final_overlay)
        present, missing = ([], []) if args.firmware_mode == "external" else inspect_records(root, requirements)
        if missing and not args.allow_incomplete:
            print(json.dumps(dict(status="MISSING_MATCHING_HARDWARE_ASSETS", files=missing), indent=2))
            return 2
        catalog = json.loads((root / "config/assets/local_assets.json").read_text())
        configuration = json.loads((root / "config/runtime/formal_single_job.json").read_text())
        frozen = (root / "config/runtime" / configuration["deployment_package"]).resolve()
        frozen.relative_to(root)
        if digest(frozen / "manifest.json") != configuration.get("expected_manifest_sha256"):
            raise ValueError("default functional manifest differs from explicit frozen pin")
        candidate = json.loads((frozen / "candidate_identity.json").read_text())
        records = records_for(catalog, configuration["asset_groups"])
        eo_references = json.loads((root / "config/applications/eo_reference.json").read_text())
        known_paths = {entry["path"] for entry in records}
        records += [entry for entry in eo_references["assets"].values() if entry["path"] not in known_paths]
        verify(root, records)
        executable = build / "formal_joint_board_test"
        with executable.open("rb") as stream:
            header = stream.read(20)
        if len(header) != 20 or header[:4] != b"\x7fELF" or header[4] != 2 or int.from_bytes(header[18:20], "little") != 183:
            raise ValueError("real AArch64 executable required, not the host validation binary")
        cache = (build / "CMakeCache.txt").read_text()
        if "HC_BUILD_EO_DEVICE:BOOL=ON" not in cache:
            raise ValueError("build must enable the real localized EO/SDK adapter")
        symbols = subprocess.check_output(["aarch64-linux-gnu-nm", "-C", str(executable)], text=True)
        for required in ("run_formal_experiment(", "dag_shared_configure", "dag_shared_soft_image", "dag_soft_npu"):
            if required not in symbols:
                raise ValueError("real execution symbol missing: " + required)
        calibration = build / "runtime_calibration_board_test"
        with calibration.open("rb") as stream:
            calibration_header = stream.read(20)
        if calibration_header[:4] != b"\x7fELF" or int.from_bytes(calibration_header[18:20], "little") != 183:
            raise ValueError("real AArch64 calibration runner required")
        calibration_symbols = subprocess.check_output(["aarch64-linux-gnu-nm", "-C", str(calibration)], text=True)
        for required in ("dag_shared_m2_frame", "dag_shared_hard_image", "dag_nms_run", "dag_soft_npu", "verify_residency_async"):
            if required not in calibration_symbols:
                raise ValueError("real calibration symbol missing: " + required)
        subprocess.run(["cmake", "--install", str(build), "--prefix", str(output)], check=True)
        if not (output / "bin/fft_npu_overlap_board_test").is_file():
            raise ValueError("independent real FFT/NPU compute probe missing")
        probe = output / "bin/fft_npu_overlap_board_test"
        with probe.open("rb") as stream:
            probe_header = stream.read(20)
        if probe_header[:4] != b"\x7fELF" or int.from_bytes(probe_header[18:20], "little") != 183:
            raise ValueError("independent probe must be AArch64")
        probe_symbols = subprocess.check_output(["aarch64-linux-gnu-nm", "-C", str(probe)], text=True)
        if "EoSession::fft_npu_probe(" not in probe_symbols or "dag_shared_probe_after_run" not in probe_symbols:
            raise ValueError("real shared FFT/NPU implementation missing from probe")
        for entry in records + present:
            target = local_path(output, entry["path"])
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(local_path(root, entry["path"]), target)
        target = local_path(output, manifest_name)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(manifest_path, target)
        for name in ("chapter453_deployment_commands.md", "chapter453_board_review_20230302.md",
                     "r10_memory_and_startup_review.md", "r10_board_commands.md", "r11_fft_npu_probe.md", "r12_multiframe_and_joint.md", "r13_runtime_windows.md", "r14_bidirectional_runtime.md", "r15_reference_execution.md", "r16_npu_timing.md", "r17_runtime_mechanisms.md", "r18_real_npu_comparison.md", "try9_resource_parallelism_review.md", "dual_rp_handoff_board_commands.md"):
            documentation = output / "docs" / name
            documentation.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(root / "docs" / name, documentation)
        verify(output, records + present)
        for name in ("memory_diagnostics.py", "export_runtime_trace.py", "audit_board_budgets.py", "inspect_w3_resources.py", "check_dual_rp_handoff_results.py"):
            utility = output / "tools" / name
            utility.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(root / "tools" / name, utility)
        constraints_path = "config/hardware/w3_resource_constraints.json"
        constraints = json.loads((root / constraints_path).read_text())
        for name in [constraints_path, "config/hardware/dual_rp_handoff.json"] + [entry["path"] for entry in constraints["sources"]]:
            target = local_path(output, name)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(local_path(root, name), target)
        status = dict(schema="formal-joint-package-v1", deployment_assets_complete=not missing,
                      formal_contract_requires_calibrated_budget_match=True,
                      default_timing_mode="ACTUAL_FEEDBACK", shared_device_domain="W3_GLOBAL_SERIAL_SUBMISSION",
                      status=("SOFTWARE_DATA_COMPLETE_EXTERNAL_FIRMWARE_BOARD_PRECHECK_REQUIRED" if args.firmware_mode == "external"
                              else "DEPLOYMENT_ASSETS_COMPLETE_BOARD_NOT_TESTED" if not missing else "INCOMPLETE_NOT_RUNNABLE_MISSING_MATCHING_HARDWARE"),
                      hardware_manifest=manifest_name, hardware_profile=hardware.get("hardware_profile"),
                      missing_hardware_assets=missing, runtime_asset_files=len(records),
                      firmware_mode=args.firmware_mode, partial_bins_included=args.firmware_mode == "bundled" and bool(present),
                      external_firmware_verification="REQUIRED_ON_BOARD_NOT_CHECKED_ON_HOST" if args.firmware_mode == "external" else None,
                      external_firmware_requirements=[dict(basename=Path(entry["path"]).name, bytes=entry["bytes"], sha256=entry["sha256"])
                                                      for entry in requirements] if args.firmware_mode == "external" else [],
                      runtime_asset_bytes=sum(entry["bytes"] for entry in records),
                      executable_sha256=digest(output / "bin/formal_joint_board_test"),
                      fft_npu_probe_executable_sha256=digest(output / "bin/fft_npu_overlap_board_test"),
                      frozen_manifest_sha256=configuration["expected_manifest_sha256"],
                      functional_mapping_id=candidate["mapping_id"], single_job_only_contract=True,
                      serial_deadline_certified=False, full_dag_resource_parallel_implemented=False,
                      calibration_executable_sha256=digest(output / "bin/runtime_calibration_board_test"),
                      calibration_cases=79, calibration_warmups=1, calibration_measurements=3,
                      calibration_policy="SERIAL_REAL_BACKENDS_WORKERS_W3_PROTECTION_RETAINED",
                      source_commit=subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=str(root), text=True).strip(),
                      source_tree_dirty=bool(subprocess.check_output(["git", "status", "--porcelain"], cwd=str(root), text=True)),
                      sar_reference_storage="SHA_VERIFIED_READ_ONLY_FILE", sar_reference_memfd_copy_bytes=0,
                      independent_memory_diagnostics=True, diagnostic_stages=["initialize", "first-submit", "full"],
                      board_run_performed=False, hardware_safety_certified=False, initial_bypass_loaded=False)
        status.update(npu_modes=["real", "timer"], npu_timing_backend_available=True,
                      timer_mode_scope="MIXED_REAL_CPU_FPGA_DPR_TIMED_NPU", timer_hardware_inference=False,
                      timer_duration_source="FROZEN_PER_NODE_RESERVED_EXECUTION", timer_backend_board_validated=False)
        (output / "PACKAGE_STATUS.json").write_text(json.dumps(status, indent=2) + "\n")
        features = dict(schema="runtime-capabilities-v1", source_commit=status["source_commit"],
                        calibration_runner=True, calibration_cases=79, warmups=1, measurements=3,
                        serial_real_backend_worker_execution=True, resume_supported=True,
                        w3_global_lock_retained=True, w3_parallelism_certified=False,
                        default_device_mode="serial", experimental_runtime_fft_npu_window_available=True,
                        compute_window_requires_explicit_acknowledgement=True, compute_window_board_validated=False,
                        isolated_fft_npu_compute_probe=True, probe_requires_explicit_risk_acknowledgement=True,
                        fft_route_prepared_before_npu_run=True, fft_probe_numerical_validation=False,
                        probe_variant="BOUNDED_MULTI_FRAME_CURRENT_EPOCH_V2", probe_default_frames=8, probe_max_frames=32,
                        independent_memory_diagnostics=True, reference_timing_review_required=True,
                        pure_fft_ip_busy_interval_available=False,
                        real_hardware_calibration_performed=False, empirical_parameters_frozen=False,
                        existing_runtime_feedback_preserved=True, baseline_scheduler_replaced=False,
                        partial_bins_included=status["partial_bins_included"], board_operator_must_prepare_firmware=True)
        (output / "FEATURE_STATUS.json").write_text(json.dumps(features, indent=2) + "\n")
        with (output / "SHA256SUMS").open("w") as checksums:
            for path in sorted(output.rglob("*")):
                if path == output / "SHA256SUMS" or not path.is_file():
                    continue
                path.resolve().relative_to(output)
                checksums.write(digest(path) + "  " + str(path.relative_to(output)) + "\n")
        print(json.dumps(status, indent=2))
        return 0 if not missing else 2
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        print("PACKAGE_FAILED: " + str(error), file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
