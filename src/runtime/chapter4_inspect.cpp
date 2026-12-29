#include "scheduling/formal_scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <iostream>
#include <stdexcept>
#include <filesystem>
#include <fstream>

int main(int argc, char** argv) {
    try {
        std::string input, digest, deployment, scenario;
        chapter4::Mode mode = chapter4::Mode::Baseline;
        bool predict = false;
        for (int index = 1; index < argc; ++index) {
            const std::string option = argv[index];
            if (option == "--predict") { predict = true; continue; }
            if (option == "--inspect-only") continue;
            if (option == "--run") throw std::runtime_error("BLOCKED: dual-model NPU/Soft FPGA adapters, safe dual-RP DPR and variable-duration admission are not qualified; inspection only");
            if (index + 1 >= argc) throw std::invalid_argument("option requires value");
            const std::string value = argv[++index];
            if (option == "--interface") input = value;
            else if (option == "--deployment") deployment = value;
            else if (option == "--scenario") scenario = value;
            else if (option == "--sha256") digest = value;
            else if (option == "--mode") {
                if (value == "Baseline") mode = chapter4::Mode::Baseline;
                else if (value == "ConfigReuse") mode = chapter4::Mode::ConfigReuse;
                else if (value == "SlackReclaim") mode = chapter4::Mode::SlackReclaim;
                else throw std::invalid_argument("unknown mode");
            } else throw std::invalid_argument("unknown option");
        }
        nlohmann::json profile;
        if (!scenario.empty()) {
            if (!deployment.empty() || !input.empty() || !digest.empty()) throw std::invalid_argument("--scenario is exclusive");
            std::ifstream stream(scenario); profile = nlohmann::json::parse(stream);
            if (profile.at("schema")!="chapter4-runtime-deployment-profile-v1" ||
                profile.at("features").at("hard_resident_dpr_skip")!=false ||
                profile.at("features").at("certified_slack_reclaim")!=false)
                throw std::invalid_argument("unsupported or uncertified deployment profile");
            deployment=(std::filesystem::path(scenario).parent_path()/profile.at("deployment_package").get<std::string>()).string();
        }
        if (!deployment.empty() && (!input.empty() || !digest.empty()))
            throw std::invalid_argument("use --deployment OR --interface/--sha256");
        const auto frozen = deployment.empty() ? std::optional<chapter4::FrozenDeployment>{} :
            chapter4::FrozenDeployment::load(deployment);
        const auto contract = frozen ? frozen->contract : chapter4::Contract::load(input,digest);
        if(!profile.is_null() && (!frozen || profile.at("commit")!=frozen->release_commit || profile.at("release")!=frozen->release))
            throw std::invalid_argument("deployment profile release/commit differs from pinned package");
        using Json = nlohmann::json;
        Json result{{"schema","chapter4-port-inspection-v1"}, {"source_sha256",contract.source_sha256},
            {"parameter_version",contract.parameter_version}, {"tick_ns",contract.tick_ns},
            {"deployment_status",contract.deployment_status}, {"hardware_executed",false},
            {"formal_live_dispatch",false}, {"certified_slack_reclaim",false}};
        result["formal_runtime_software_integrated"] = true;
        result["board_ready"] = false;
        result["inspection_scope"] = "package/model only; no device opened or Bypass loaded";
        if (!profile.is_null()) {
            result["sar_input_mode"] = profile.at("sar_input_mode");
            result["qualification_blockers"] = profile.at("qualification_blockers");
            result["logical_to_physical"] = profile.at("logical_to_physical");
        }
        if (frozen) {
            result["frozen_release_commit"] = frozen->release_commit;
            result["frozen_release"] = frozen->release;
            result["mapping_id"] = frozen->mapping_id;
            result["manifest_sha256"] = frozen->manifest_sha256;
            result["window_ms"] = {frozen->window_start,frozen->window_end};
            result["initial_rp"] = contract.initial_rm;
            result["policy_weights"] = frozen->policy_weights;
            result["soft_active_limit_per_stream"] = 3;
            result["overload"] = "DROP_INCOMING; independent Soft task identities";
        }
        result["mode"] = mode == chapter4::Mode::Baseline ? "Baseline" : mode == chapter4::Mode::ConfigReuse ? "ConfigReuse" : "SlackReclaim";
        chapter4::Schedule jobs;
        for (const auto& entry : contract.tasks) {
            const auto& task = entry.second;
            size_t edges = 0;
            for (const auto& node : task.nodes) edges += node.second.predecessors.size();
            Json row{{"id",task.id}, {"name",task.name}, {"hard",task.hard}, {"period_ticks",task.period},
                     {"offset_ticks",task.offset}, {"nodes",task.nodes.size()}, {"edges",edges}, {"paths",task.paths.size()}};
            row["deadline_ticks"] = task.deadline ? Json(*task.deadline) : Json(nullptr);
            result["tasks"].push_back(row);
            if (task.hard) {
                chapter4::JobSnapshot job;
                job.task = task.id; job.id = 1; job.release = task.offset;
                jobs[{task.id,1}] = job;
            }
        }
        if (predict) {
            const auto prediction = chapter4::predict_hard(contract,jobs,0);
            for (const auto& entry : prediction) for (const auto& node : entry.second.predictions) {
                Json row{{"task_id",entry.first.first}, {"job_id",entry.first.second}, {"node_id",node.first},
                         {"external_node_id",contract.tasks.at(entry.first.first).nodes.at(node.first).external_id}};
                row["cpu"] = Json::array();
                for (const auto& interval : node.second.cpu) row["cpu"].push_back({interval.start,interval.end});
                if (node.second.device) {
                    row["device"] = {node.second.device->start,node.second.device->end};
                    row["config_end"] = node.second.config_end;
                }
                result["model_prediction"].push_back(row);
            }
        }
        chapter4::FormalScheduler scheduler(contract,mode);
        result["mode_scope"] = "kernel/ledger only; ConfigReuse residency needs actual callbacks; SlackReclaim shadow only";
        std::cout << result.dump(2) << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "chapter4 inspection failed: " << error.what() << '\n';
        return 1;
    }
}
