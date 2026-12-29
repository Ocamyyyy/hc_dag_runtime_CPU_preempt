import json
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    executable, source = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="hc-pilot-cli-") as scratch:
        output = Path(scratch) / "must-not-exist"
        base = [executable, "--root", source, "--single-job", "--output", str(output)]
        inspected = subprocess.run(base + ["--inspect-only"], capture_output=True, text=True, check=True)
        report = json.loads(inspected.stdout)
        assert report["scheduled_computation_nodes"] == 51 and len(report["tasks"]) == 4
        assert not report["hardware_executed"] and not report["ready_for_run"]
        qualification = report["npu_switch_qualification"]
        assert qualification["status"] == "VERIFIED_TWO_RESIDENT_SESSIONS_ABA_BIT_EXACT_PASS"
        assert qualification["DPR_count"] == 0 and not qualification["post_session_DPR_qualified"]
        assert not qualification["physical_free_allowed"] and not qualification["runtime_adapter_ported"]
        assert [task["release_count"] for task in report["tasks"]] == [1, 1, 1, 1]
        assert [task["period_us"] for task in report["tasks"]] == [15001000, 90001000, 15000000, 15000000]
        assert [task["offset_us"] for task in report["tasks"]] == [0, 0, 7300000, 14800000]
        refused = subprocess.run(base + ["--run"], capture_output=True, text=True)
        assert refused.returncode == 2 and "BLOCKED" in refused.stderr
        assert not json.loads(refused.stdout)["hardware_executed"] and not output.exists()
        conflict = subprocess.run(base + ["--periodic"], capture_output=True, text=True)
        assert conflict.returncode != 0
        for flag in ("--experimental-npu-dpr", "--acknowledge-unverified-dpr"):
            assert subprocess.run(base + [flag], capture_output=True).returncode != 0
        enabled = subprocess.run(base + ["--inspect-only", "--experimental-npu-dpr", "--acknowledge-unverified-dpr"],
                                 capture_output=True, text=True, check=True)
        policy = json.loads(enabled.stdout)
        assert policy["dpr_admission_policy"] == "EXPERIMENTAL_UNVERIFIED_NPU_DPR"
        assert policy["dpr_experimental_authorization"] and not policy["dpr_safety_certified"]
        assert not policy["hardware_executed"] and not policy["ready_for_run"]
    print("PILOT_CLI_PASS read-only 4/51 plan, unchanged periods, explicit blocked run, no output directory or hardware initialization")


if __name__ == "__main__":
    main()
