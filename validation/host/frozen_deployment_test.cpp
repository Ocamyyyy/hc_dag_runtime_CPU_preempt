#include "scheduling/formal_scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void require(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
size_t edge_count(const chapter4::Task& task) {
    size_t count = 0;
    for (const auto& node : task.nodes) count += node.second.predecessors.size();
    return count;
}
}

int main(int argc, char** argv) {
    std::filesystem::path scratch;
    try {
        require(argc == 2,"source root required");
        const auto root = std::filesystem::path(argv[1])/"references/chapter4/formal_dual_soft_20261229";
        const auto frozen = chapter4::FrozenDeployment::load(root.string());
        const auto& tasks = frozen.contract.tasks;
        require(tasks.size() == 4 && frozen.window_end == 900001,"four frozen instances/window");
        require(tasks.at(0).nodes.size() == 8 && edge_count(tasks.at(0)) == 8,"Hard EO 8/8");
        require(tasks.at(1).nodes.size() == 31 && edge_count(tasks.at(1)) == 36,"Hard SAR 31/36");
        for (int identity : {2,3}) {
            const auto& task = tasks.at(identity);
            require(task.nodes.size() == 6 && edge_count(task) == 5 && !task.hard,"dual Soft 6/5");
            require(task.period == 15000 && !task.deadline,"Soft best effort period");
            std::map<std::string,chapter4::ExecutionBinding> bindings;
            for (const auto& node : task.nodes) {
                const bool cpu = node.second.type == NodeType::CPU;
                bindings[node.second.external_id] = {900,cpu ? 0 : -1,cpu ? 0 : -1,
                    node.second.type == NodeType::FPGA ? 1 : -1,node.second.type == NodeType::FPGA ? 1 : -1};
            }
            const auto prototype = frozen.instantiate(identity,bindings);
            require(prototype.task_id == task.name && prototype.max_active_jobs == 3 &&
                    prototype.drop_incoming_when_full,"per-stream template overload contract");
        }
        require(tasks.at(2).name == "soft_eo_1" && tasks.at(3).name == "soft_eo_2" &&
                tasks.at(2).offset == 7300 && tasks.at(3).offset == 14800,"independent Soft names/offsets");
        require(tasks.at(0).period == 15001 && tasks.at(1).period == 90001 &&
                tasks.at(0).deadline == 15000 && tasks.at(1).deadline == 90000,"Hard freeze timing");
        require(frozen.contract.initial_rm.at(10) == "Bypass" && frozen.contract.initial_rm.at(11) == "Bypass",
                "model requires both Bypass; not evidence of actual loading");
        chapter4::Schedule jobs;
        for (int identity : {0,1}) {
            chapter4::JobSnapshot job;
            job.task = identity; job.id = 1; jobs[{identity,1}] = job;
        }
        const auto prediction = chapter4::predict_hard(frozen.contract,jobs,0);
        require(prediction.at({0,1}).predictions.size() == 8 && prediction.at({1,1}).predictions.size() == 31,
                "frozen prediction instantiated without Python simulator");
        std::ifstream benchmark_file(root/"benchmark/resource_trace.json");
        const auto benchmark=nlohmann::json::parse(benchmark_file);
        unsigned compared=0;
        for (const auto& interval:benchmark) {
            const auto& label=interval.at("label");
            if (label.is_null() || label.at(1)!=0 || label.at(2)!="1") continue;
            const auto& plan=prediction.at({0,1}).predictions.at(label.at(3).get<int>());
            if (label.at(0)=="cpu") {
                require(plan.cpu.size()==1 && plan.cpu.front().start==interval.at("start") &&
                        plan.cpu.front().end==interval.at("end"),"first Hard EO frozen CPU interval differential");
            } else if (label.at(0)=="npu") {
                require(label.at(0)=="npu" && plan.device && plan.device->start==interval.at("start") &&
                        plan.device->end==interval.at("end"),"first Hard EO frozen NPU interval differential");
            } else if (label.at(0)=="config" || label.at(0)=="rec") {
                require(plan.device && plan.device->start==interval.at("start") && plan.config_end==interval.at("end"),
                        "first Hard EO frozen CONFIG/Rec interval differential");
            } else {
                require(label.at(0)=="fpga" && plan.device && plan.config_end==interval.at("start") &&
                        plan.device->end==interval.at("end"),"first Hard EO frozen FPGA execution interval differential");
            }
            ++compared;
        }
        require(compared==10,"all first Hard EO CPU/NPU/CONFIG/Rec/FPGA intervals compared before first Soft release; not full-window equivalence");
        chapter4::FormalScheduler scheduler(frozen.contract);
        scheduler.update(prediction,0);
        bool premature=false;
        try { scheduler.retire_settled_job({0,1}); } catch (const std::exception&) { premature=true; }
        require(premature,"unfinished Hard state cannot be retired");
        auto completed=prediction;
        for (const auto& node:tasks.at(0).nodes) completed.at({0,1}).completed.insert(node.first);
        scheduler.update(completed,0);
        const auto future=scheduler.future_reservations();
        scheduler.retire_settled_job({0,1});
        require(scheduler.schedule().size()==1 && scheduler.schedule().count({1,1}) &&
                scheduler.future_reservations()==future,"retirement preserves other Hard work and all future reservations");
        chapter4::FormalScheduler bounded(chapter4::Contract{});
        unsigned archived=0;
        bounded.set_trace_sink([&](std::string) { ++archived; });
        for(unsigned index=0; index<8300; ++index) bounded.update({},index);
        require(archived==8300 && bounded.trace_evictions()==108,"scheduler ring is bounded; every update reaches archive sink");
        scratch = std::filesystem::temp_directory_path()/ ("hc-frozen-test-"+std::to_string(getpid()));
        require(std::filesystem::create_directory(scratch),"exclusive scratch");
        std::filesystem::copy(root,scratch,std::filesystem::copy_options::recursive);
        std::ofstream(scratch/"contracts/soft_eo/graph.json",std::ios::app) << ' ';
        bool rejected = false;
        try { chapter4::FrozenDeployment::load(scratch.string()); } catch (const std::exception&) { rejected = true; }
        require(rejected,"tampered payload rejected by pinned manifest");
        std::filesystem::copy_file(root/"contracts/soft_eo/graph.json",scratch/"contracts/soft_eo/graph.json",
                                   std::filesystem::copy_options::overwrite_existing);
        std::ofstream(scratch/"SHA256SUMS",std::ios::trunc).close();
        rejected=false;
        try { chapter4::FrozenDeployment::load(scratch.string()); } catch (const std::exception&) { rejected=true; }
        require(rejected,"truncated checksum list rejected even when payload bytes are unchanged");
        std::filesystem::remove_all(scratch);
        std::cout << "FROZEN_DEPLOYMENT_PASS 79 SHA payloads; four tasks; 8/8,31/36,6/5,6/5; independent dual Soft\n";
        return 0;
    } catch (const std::exception& error) {
        if (!scratch.empty()) std::filesystem::remove_all(scratch);
        std::cerr << error.what() << '\n'; return 1;
    }
}
