#include "scheduling/formal_scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <iostream>
#include <stdexcept>

int main(int argc, char** argv) {
    try {
        std::string input, digest;
        chapter4::Mode mode = chapter4::Mode::Baseline;
        bool predict = false;
        for (int index = 1; index < argc; ++index) {
            const std::string option = argv[index];
            if (option == "--predict") { predict = true; continue; }
            if (option == "--run") throw std::runtime_error("BLOCKED: formal live dispatch/preemption/DFX/model switching not integrated; use inspection only");
            if (index + 1 >= argc) throw std::invalid_argument("option requires value");
            const std::string value = argv[++index];
            if (option == "--interface") input = value;
            else if (option == "--sha256") digest = value;
            else if (option == "--mode") {
                if (value == "Baseline") mode = chapter4::Mode::Baseline;
                else if (value == "ConfigReuse") mode = chapter4::Mode::ConfigReuse;
                else if (value == "SlackReclaim") mode = chapter4::Mode::SlackReclaim;
                else throw std::invalid_argument("unknown mode");
            } else throw std::invalid_argument("unknown option");
        }
        const auto contract = chapter4::Contract::load(input,digest);
        using Json = nlohmann::json;
        Json result{{"schema","chapter4-port-inspection-v1"}, {"source_sha256",contract.source_sha256},
            {"parameter_version",contract.parameter_version}, {"tick_ns",contract.tick_ns},
            {"deployment_status",contract.deployment_status}, {"hardware_executed",false},
            {"formal_live_dispatch",false}, {"certified_slack_reclaim",false}};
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
