import json
from pathlib import Path
import subprocess
import sys
import tempfile
import shutil
import hashlib
import csv


def main():
    executable, source, inspector = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="hc-pilot-cli-") as scratch:
        memory_log = Path(scratch) / "memory.jsonl"
        subprocess.run([sys.executable, str(Path(source) / "tools/memory_diagnostics.py"),
                        "--output", str(memory_log)], check=True, capture_output=True)
        memory_summary = subprocess.run([sys.executable, str(Path(source) / "tools/memory_diagnostics.py"),
                                        "--summarize", str(memory_log)], check=True, capture_output=True, text=True)
        assert json.loads(memory_summary.stdout)["malformed_records"] == 0
        output = Path(scratch) / "must-not-exist"
        base = [executable, "--root", source, "--single-job", "--output", str(output)]
        inspected = subprocess.run(base + ["--inspect-only"], capture_output=True, text=True, check=True)
        report = json.loads(inspected.stdout)
        explicit_real = subprocess.run(base + ["--inspect-only", "--npu-mode", "real"], capture_output=True, text=True, check=True)
        explicit_real = json.loads(explicit_real.stdout)
        assert report["npu_mode"] == explicit_real["npu_mode"] == "real"
        assert explicit_real["npu_hardware_inference"] and not explicit_real["hardware_executed"]
        assert explicit_real["deployment"] == report["deployment"]
        assert explicit_real["tasks"] == report["tasks"]
        timer = subprocess.run(base + ["--inspect-only", "--npu-mode", "timer"], capture_output=True, text=True, check=True)
        timer = json.loads(timer.stdout)
        assert timer["npu_mode"] == "timer" and timer["npu_sdk_sessions_created"] == 0
        assert timer["deployment"] == explicit_real["deployment"]
        assert [(task["task_id"], task["offset_us"], task["period_us"], task["release_count"]) for task in timer["tasks"]] == [
            (task["task_id"], task["offset_us"], task["period_us"], task["release_count"]) for task in explicit_real["tasks"]]
        assert not timer["npu_hardware_inference"] and not timer["hardware_executed"]
        assert sorted(item["duration_us"] for item in timer["npu_timing_parameters"]) == [92000, 308000, 480000, 480000]
        assert all(not item["physical_dma"] and not item["rec"] for item in timer["npu_timing_parameters"])
        assert not any("Session-resident DPR" in error for error in timer["preflight_errors"])
        invalid_timer = subprocess.run(base + ["--inspect-only", "--npu-mode", "timer", "--device-mode", "fft-npu-window"], capture_output=True)
        assert invalid_timer.returncode != 0
        directed = subprocess.run(base + ["--inspect-only", "--phase-scenario", "config/experiments/fft_npu_bidirectional.json"], capture_output=True, text=True)
        directed_report = json.loads(directed.stdout)
        assert directed_report["frozen_offsets_changed_in_memory_only"]
        assert not directed_report["directed_scenario_rta_certified"]
        assert directed_report["scheduled_computation_nodes"] == 51
        assert [task["offset_us"] for task in directed_report["tasks"]] == [0, 0, 42000000, 44000000]
        assert report["scheduled_computation_nodes"] == 51 and len(report["tasks"]) == 4
        assert not report["hardware_executed"] and not report["ready_for_run"]
        assert report["real_entrypoint_wired"] and report["backend_blockers"] == []
        assert report["boot_file_checked"] is False
        assert not any("--confirm-current-boot required" in error for error in report["preflight_errors"])
        assert report["deployment"]["release"] == "chapter4-four-rm-single-job-calibrated-r4-20261230"
        assert report["deployment"]["release_commit"] == "878969d7c20a8a99b04b67d1e43d90135d9f886d"
        assert report["deployment"]["mapping_id"] == "2a7ede9ec8ea6e45"
        assert report["single_job_only_contract"] and not report["serial_deadline_certified"]
        assert report["calibration_budget_match"]
        finite_base = [executable, "--root", source, "--inspect-only", "--release-plan",
                       "config/experiments/four_rm_two_jobs.json", "--device-mode", "rp-phased"]
        finite = subprocess.run(finite_base, capture_output=True, text=True, check=True)
        finite = json.loads(finite.stdout)
        assert finite["finite_functional_validation"] and not finite["periodic_deadline_certified"]
        assert finite["single_job_only_contract"] and finite["deployment"] == report["deployment"]
        assert finite["scheduled_computation_nodes"] == 102
        assert [task["release_count"] for task in finite["tasks"]] == [2, 2, 2, 2]
        assert finite["last_hard_absolute_deadline_ms"] == 360001
        derived = subprocess.run([executable, "--root", source, "--inspect-only", "--device-mode", "rp-phased",
                                  "--release-plan", "config/experiments/three_rm_two_jobs.json", "--functional-profile",
                                  "config/experiments/three_rm_profile.json"], capture_output=True, text=True, check=True)
        derived = json.loads(derived.stdout)
        assert derived["deployment"]["mapping_id"] == "r21-three-rm-cpu-m2-soft-rp1-v1"
        assert not derived["old_rta_and_initial_slack_inherited"]
        assert derived["soft352_writer_phases_enabled"] and not derived["local_dpr_concurrent_runtime_qualified"]
        assert derived["calibration_budget_match"] and derived["scheduled_computation_nodes"] == 102
        assert [item["period_us"] for item in derived["tasks"]] == [item["period_us"] for item in finite["tasks"]]
        assert [item["offset_us"] for item in derived["tasks"]] == [item["offset_us"] for item in finite["tasks"]]
        directed = subprocess.run([executable, "--root", source, "--inspect-only", "--single-job", "--device-mode", "rp-phased",
                                  "--functional-profile", "config/experiments/three_rm_profile.json", "--phase-scenario",
                                  "config/experiments/three_rm_fft_image_handoff.json", "--require-rp-handoff",
                                  "--sar-reference-storage", "hybrid-bounded", "--lease-mode", "ownership-checkpoint"],
                                 capture_output=True, text=True, check=True)
        directed = json.loads(directed.stdout)
        assert directed["scheduled_computation_nodes"] == 51 and directed["require_rp_handoff"]
        assert directed["sar_matrix_cache_bound_bytes"] == 100663296
        assert directed["lease_mode"] == "ownership-checkpoint"
        window = subprocess.run([executable, "--root", source, "--inspect-only", "--duration-ms", "300001",
                                 "--timeout-ms", "600000", "--functional-window", "--device-mode", "rp-phased",
                                 "--functional-profile", "config/experiments/three_rm_profile.json",
                                 "--sar-reference-storage", "hybrid-bounded"], capture_output=True, text=True, check=True)
        window = json.loads(window.stdout)
        assert [task["release_count"] for task in window["tasks"]] == [5, 2, 5, 5]
        assert window["minimum_window_timeout_ms"] == 420001 and window["duration_ms"] == 300001
        assert window["sar_output_slots"] == 4 and not window["periodic_deadline_certified"]
        frozen = subprocess.run([executable, "--root", source, "--inspect-only", "--configuration", "config/runtime/final_periodic.json",
                                 "--duration-ms", "300001", "--timeout-ms", "600000", "--device-mode", "rp-phased",
                                 "--npu-mode", "real", "--sar-reference-storage", "hybrid-bounded", "--lease-mode", "ownership-checkpoint",
                                 "--acknowledge-resource-model-gap"], capture_output=True, text=True, check=True)
        frozen = json.loads(frozen.stdout)
        assert frozen["deployment"]["mapping_id"] == "4c31c2b7d7e6b532"
        assert frozen["scheduled_computation_nodes"] == 314 and [item["release_count"] for item in frozen["tasks"]] == [5, 4, 20, 5]
        assert frozen["calibration_budget_match"] and not frozen["DEPLOYMENT_APPROVED"]
        assert frozen["feedback_semantics"].startswith("FROZEN_WAIT_WINDOW")
        assert frozen["application_mapping_errors"] == []
        assert frozen["hard_eo_cpu_context_policy"].startswith("NODE_AFFINITY")
        compared = subprocess.run([sys.executable, str(Path(source) / "tools/compare_frozen_experiment.py"),
                                  "--contract", str(Path(source) / "references/chapter4/r22_qha93608_board_candidate_20261231"),
                                  "--output", str(Path(scratch) / "frozen-comparison")], capture_output=True, text=True, check=True)
        comparison = json.loads(compared.stdout)
        assert comparison["per_mode_nodes"] == {"BUDGET":314,"MEASURED_REFERENCE":314}
        fixture = Path(scratch) / "comparison-fixture"
        (fixture / "export").mkdir(parents=True)
        contract = Path(source) / "references/chapter4/r22_qha93608_board_candidate_20261231"
        interface = json.loads((contract / "runtime_interface.json").read_text())
        names = {item["task_id"]:item["name"] for item in frozen["tasks"]}
        (fixture / "initialization.json").write_text(json.dumps(dict(
            manifest_sha256=frozen["deployment"]["manifest_sha256"], mapping_id=frozen["deployment"]["mapping_id"], tick_ns=interface["tick_ns"])))
        (fixture / "events.jsonl.status.json").write_text('{"complete":true}')
        event = dict(task_id=names[3],job_id=names[3]+"_job1",node_id="E4_NMS",resource_id=10,request_id=1)
        (fixture / "events.jsonl").write_text("\n".join(json.dumps(dict(event,**item)) for item in (
            dict(event="CONFIG_BEGIN",time_us=1),dict(event="CONFIG_COMPLETE",time_us=3,start_us=1,end_us=3),
            dict(event="CONFIG_REUSE",time_us=5))))
        for filename in ("nodes", "jobs"):
            with (contract / "simulation_reference/BUDGET" / (filename+".csv")).open(encoding="utf-8-sig",newline="") as stream:
                references = list(csv.DictReader(stream))
            rows = []
            for item in references:
                task, sequence = int(item["task_id"]),int(item["job_id"])
                row = dict(task_id=names[task],job_id=names[task]+"_job"+str(sequence))
                if filename == "nodes":
                    row.update(node_id=interface["external_node_ids"][str(task)+":"+item["node_id"]],
                               actual_start_us=int(item["start"])*1000,actual_end_us=int(item["completion"])*1000)
                else:
                    row.update(response_us=int(item["response"])*1000,status="COMPLETED")
                rows.append(row)
            with (fixture / "export" / (filename+".csv")).open("w",newline="") as stream:
                writer=csv.DictWriter(stream,fieldnames=list(rows[0]));writer.writeheader();writer.writerows(rows)
        (fixture / "export/resources.csv").write_text("resource_id,start_us,end_us\n")
        aligned = subprocess.run([sys.executable,str(Path(source)/"tools/compare_frozen_experiment.py"),
                                  "--contract",str(contract),"--run",str(fixture),"--output",str(Path(scratch)/"fixture-aligned")],
                                 capture_output=True,text=True,check=True)
        assert json.loads(aligned.stdout)["missing_board_nodes"] == 0
        with (Path(scratch)/"fixture-aligned/rp_configuration_history.csv").open(encoding="utf-8-sig",newline="") as stream:
            history=list(csv.DictReader(stream))
        assert [item["actual_DPR"] for item in history] == ["True","False"]
        assert [item["offset_us"] for item in directed["tasks"]] == [20000000, 0, 80000000, 85000000]
        assert finite["minimum_timeout_ms"] == 420001 and finite["timeout_ms"] == 600000
        for extra in (["--single-job"], ["--periodic"], ["--timeout-ms", "300000"], ["--device-mode", "serial"]):
            assert subprocess.run(finite_base + extra, capture_output=True).returncode != 0
        assert [(task["period_us"], task["offset_us"]) for task in finite["tasks"]] == [
            (task["period_us"], task["offset_us"]) for task in report["tasks"]]
        assert report["sar_reference_storage"] == "file" and report["diagnostic_stage"] == "full"
        assert report["device_mode"] == "serial" and not report["compute_window_hardware_validated"]
        experimental = subprocess.run(base + ["--inspect-only", "--device-mode", "fft-npu-window",
            "--experimental-npu-dpr", "--acknowledge-unverified-dpr"], capture_output=True, text=True, check=True)
        experimental_report = json.loads(experimental.stdout)
        assert experimental_report["device_mode"] == "fft-npu-window" and not experimental_report["hardware_executed"]
        domains = {item["serialization_domain"] for item in experimental_report["resource_capabilities"] if item["resource_id"]==20}
        assert domains == ({"eo.npu.context"} if experimental_report["sdk_linked"] else set())
        assert subprocess.run(base + ["--device-mode", "fft-npu-window"], capture_output=True).returncode != 0
        assert report["w3_current_boot_admission"]["read_only_check"]
        for stage in ("initialize", "first-submit"):
            inspected_stage = subprocess.run(base + ["--inspect-only", "--diagnostic-stage", stage],
                                             capture_output=True, text=True, check=True)
            assert json.loads(inspected_stage.stdout)["diagnostic_stage"] == stage
        assert subprocess.run(base + ["--inspect-only", "--diagnostic-stage", "invalid"], capture_output=True).returncode != 0
        sar = report["tasks"][1]["bindings"]
        mapping = json.loads((Path(source) / "references/chapter4/calibrated_r4_four_rm_single_job_20261230/candidate_identity.json").read_text())["complete_mapping"]
        for index, node in enumerate(sar):
            assert node["resource_id"] == mapping["1:" + str(index)]
        fpga_nodes = [node for node in sar if node["resource_id"] in (10, 11)]
        m2_nodes = [node for node in fpga_nodes if node["resource_id"] == 11]
        assert m2_nodes
        for node in fpga_nodes:
            assert node["implementation_present"] and node["capability_matches"], node
        for node in m2_nodes:
            assert node["function_id"] in (110, 130, 150), node
            assert node["rp_id"] == 1 and node["configuration_id"] == 200, node
        qualification = report["npu_switch_qualification"]
        assert qualification["status"] == "VERIFIED_TWO_RESIDENT_SESSIONS_ABA_BIT_EXACT_PASS"
        assert qualification["DPR_count"] == 0 and not qualification["post_session_DPR_qualified"]
        assert not qualification["physical_free_allowed"] and qualification["runtime_adapter_ported"]
        assert [task["release_count"] for task in report["tasks"]] == [1, 1, 1, 1]
        assert [task["period_us"] for task in report["tasks"]] == [60001000, 180001000, 60000000, 60000000]
        assert [task["offset_us"] for task in report["tasks"]] == [0, 0, 7300000, 14800000]
        refused = subprocess.run(base + ["--run"], capture_output=True, text=True)
        assert refused.returncode == 2 and "PREFLIGHT_FAILED" in refused.stderr
        assert not json.loads(refused.stdout)["hardware_executed"] and not output.exists()
        conflict = subprocess.run(base + ["--periodic"], capture_output=True, text=True)
        assert conflict.returncode != 0
        functional_periodic = subprocess.run([executable, "--root", source, "--inspect-only", "--periodic",
                                             "--timeout-ms", "1000000"], capture_output=True, text=True)
        assert functional_periodic.returncode != 0 and "does not authorize periodic" in functional_periodic.stderr
        for flag in ("--experimental-npu-dpr", "--acknowledge-unverified-dpr"):
            assert subprocess.run(base + [flag], capture_output=True).returncode != 0
        enabled = subprocess.run(base + ["--inspect-only", "--experimental-npu-dpr", "--acknowledge-unverified-dpr"],
                                 capture_output=True, text=True, check=True)
        policy = json.loads(enabled.stdout)
        assert policy["dpr_admission_policy"] == "EXPERIMENTAL_UNVERIFIED_NPU_DPR"
        assert policy["dpr_experimental_authorization"] and not policy["dpr_safety_certified"]
        assert not policy["hardware_executed"] and not policy["ready_for_run"]
        checked = subprocess.run([inspector, "--scenario", str(Path(source) / "config/scheduling/formal_dual_soft.json"),
                                  "--inspect-only"], capture_output=True, text=True, check=True)
        checked = json.loads(checked.stdout)
        assert checked["frozen_release_commit"] == "167a0c14f8695eb932bd55deae16de5c800c07e7"
        assert checked["mapping_id"] == "72ee495fa78ee209"
        profile = json.loads((Path(source) / "config/scheduling/formal_dual_soft.json").read_text())
        profile["deployment_package"] = str(Path(source) / "references/chapter4/formal_dual_soft_20261229_v2")
        profile["commit"] = "51323ca00819b0d93b9d08925987faafca226166"
        mismatched = Path(scratch) / "mismatched-v1-v2.json"
        mismatched.write_text(json.dumps(profile))
        mismatch = subprocess.run([inspector, "--scenario", str(mismatched)], capture_output=True, text=True)
        assert mismatch.returncode != 0 and "release/commit differs" in mismatch.stderr
        profile = json.loads((Path(source) / "config/hardware/formal_joint_try9.json").read_text())
        assert len(profile["firmware"]) == 6 and not profile["boot_file_required"] and "boot" not in profile
        assert profile["initial_configuration"]["RP0"] == "FFT" and profile["initial_configuration"]["RP1"] == "ImageMake"
        selected = subprocess.run(base + ["--inspect-only", "--hardware-manifest", "config/hardware/formal_joint_try9.json"],
                                  capture_output=True, text=True, check=True)
        selected = json.loads(selected.stdout)
        assert selected["boot_file_checked"] is False and "boot_file" not in selected
        assert selected["initial_configuration"]["RP0"] == "FFT" and len(selected["firmware_assets"]) == 6
        assert selected["firmware_mode"] == "external" and not selected["firmware_copy_required"] and not selected["flags_written"]
        assert all(Path(asset["path"]).parent == Path("/lib/firmware") for asset in selected["firmware_assets"])
        assert not any("BOOT" in error for error in selected["preflight_errors"])
        sys.path.insert(0, str(Path(source) / "tools"))
        from prepare_formal_joint_package import hardware_records
        assert len(hardware_records(profile)) == 6
        deployed = Path(scratch) / "deployment"
        shutil.copytree(Path(source) / "config", deployed / "config", ignore=shutil.ignore_patterns("frames.csv"))
        shutil.copytree(Path(source) / "references/chapter4", deployed / "references/chapter4")
        shutil.copytree(Path(source) / "references/hardware/dual_model_aba", deployed / "references/hardware/dual_model_aba")
        external = Path(scratch) / "external-firmware"
        external.mkdir()
        fixture = json.loads(json.dumps(profile))
        for index, entry in enumerate(fixture["firmware"]):
            payload = ("SOFTWARE_TEST_NOT_A_BITSTREAM_" + str(index)).encode()
            (external / entry["basename"]).write_bytes(payload)
            entry["bytes"] = len(payload)
            entry["sha256"] = hashlib.sha256(payload).hexdigest()
        (deployed / "config/hardware/fixture.json").write_text(json.dumps(fixture))
        command = [executable, "--root", str(deployed), "--inspect-only", "--verify-assets",
                   "--hardware-manifest", "config/hardware/fixture.json", "--firmware-mode", "external",
                   "--firmware-root", str(external)]
        stamps = {path.name: path.stat().st_mtime_ns for path in external.iterdir()}
        inspected = subprocess.run(command, capture_output=True, text=True)
        assert inspected.returncode == 2
        inspected = json.loads(inspected.stdout)
        assert all(asset["sha256_matches"] for asset in inspected["firmware_assets"])
        assert not inspected["firmware_copy_required"] and not inspected["flags_written"]
        boot_id = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        lease_directory = deployed / "data/eo/w3-state" / boot_id
        lease_directory.mkdir(parents=True)
        lease = lease_directory / "lease.json"
        lease.write_text('{"fixture": "HOST_TEST_NOT_HARDWARE"}\n')
        retained = subprocess.run(command, capture_output=True, text=True)
        assert retained.returncode == 2
        retained_report = json.loads(retained.stdout)
        assert retained_report["w3_current_boot_admission"]["lease_present"]
        assert any("current-boot lease" in error for error in retained_report["preflight_errors"])
        assert lease.read_text() == '{"fixture": "HOST_TEST_NOT_HARDWARE"}\n'
        assert stamps == {path.name: path.stat().st_mtime_ns for path in external.iterdir()}
        (external / fixture["firmware"][0]["basename"]).write_bytes(b"corrupt")
        corrupted = subprocess.run(command, capture_output=True, text=True)
        assert corrupted.returncode == 2 and not json.loads(corrupted.stdout)["firmware_assets"][0]["sha256_matches"]
        malformed = Path(scratch) / "wrong-rp.json"
        profile["firmware"][0]["rp_id"] = 1
        malformed.write_text(json.dumps(profile))
        invalid = subprocess.run(base + ["--hardware-manifest", str(malformed)], capture_output=True, text=True)
        assert invalid.returncode != 0
    print("PILOT_CLI_PASS real experiment entry wired; read-only 4/51 plan; absent hardware/assets fail preflight without opening devices")


if __name__ == "__main__":
    main()
