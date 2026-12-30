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
        const auto latest_root=root.parent_path()/"formal_dual_soft_20261229_v2";
        const auto latest=chapter4::FrozenDeployment::load(latest_root.string());
        const auto functional_root=root.parent_path()/"calibrated_r4_four_rm_single_job_20261230";
        const auto functional=chapter4::FrozenDeployment::load(functional_root.string(),
            "bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480");
        require(chapter4::FrozenDeployment::load(functional_root.string()).contract.source_sha256==functional.contract.source_sha256,
            "built-in functional manifest pin selects the new interface, not historical v1");
        require(functional.single_job_only && !functional.serial_deadline_certified && functional.release_limits.size()==4,
            "functional release gate, not serial hard deadline certification");
        require(functional.mapping_id=="2a7ede9ec8ea6e45" &&
            functional.release_commit=="878969d7c20a8a99b04b67d1e43d90135d9f886d","functional tag and mapping identity");
        require(functional.contract.tasks.at(0).period==60001 && functional.contract.tasks.at(1).period==180001 &&
            functional.contract.tasks.at(2).offset==7300 && functional.contract.tasks.at(3).offset==14800,
            "new periods and original independent Soft offsets");
        chapter4::validate_reserved_demands(functional.contract,
            (std::filesystem::path(argv[1])/"config/calibration/parameters_for_reanalysis.json").string(),
            {{0,"hard_eo"},{1,"hard_sar"},{2,"soft_eo"},{3,"soft_eo"}});
        unsigned functional_nodes=0;std::set<std::pair<int,std::string>> rms;
        for(const auto& task:functional.contract.tasks){
            require(functional.release_limits.at(task.first)==1,"each task has exactly one release");
            functional_nodes+=task.second.nodes.size();
            for(const auto& node:task.second.nodes)if(node.second.type==NodeType::FPGA)rms.emplace(node.second.resource,node.second.rm);
        }
        require(functional_nodes==51 && rms==std::set<std::pair<int,std::string>>{{10,"FFT"},{10,"NMS"},{11,"M2"},{11,"ImageMake"}},
            "51 nodes, four actual mapped RMs");
        require(functional.contract.tasks.at(0).nodes.size()==8&&edge_count(functional.contract.tasks.at(0))==8&&
                functional.contract.tasks.at(1).nodes.size()==31&&edge_count(functional.contract.tasks.at(1))==36&&
                functional.contract.tasks.at(2).nodes.size()==6&&edge_count(functional.contract.tasks.at(2))==5&&
                functional.contract.tasks.at(3).nodes.size()==6&&edge_count(functional.contract.tasks.at(3))==5,
                "functional DAG contracts retain 8/8,31/36,6/5,6/5");
        const auto explicitly_pinned=chapter4::FrozenDeployment::load(latest_root.string(),"70a51eeb9816710e1a118944f31a7b1b60707c097cf0f2b5b909799d97b79004");
        require(explicitly_pinned.mapping_id==latest.mapping_id,"explicit manifest pin validates whole external release");
        bool bad_pin=false;try{chapter4::FrozenDeployment::load(latest_root.string(),std::string(64,'0'));}catch(const std::exception&){bad_pin=true;}
        require(bad_pin,"wrong external manifest pin rejected");
        require(latest.mapping_id=="72ee495fa78ee209"&&latest.release_commit=="167a0c14f8695eb932bd55deae16de5c800c07e7",
                "v2 release metadata comes from the pinned tag rather than old manifest source_commit");
        require(latest.contract.source_sha256=="8a15e7900abb66ee15d00cfa18a0d0790567fddfab7c9c4dfa5b4ea1700901e6","v2 complete interface identity");
        double minimum=static_cast<double>(INT64_MAX);
        for(const auto& path:latest.contract.tasks.at(1).initial_slack)minimum=std::min(minimum,path.second);
        require(minimum==1616,"v2 SAR path budget replaces old 1620");
        unsigned mapping_changes=0;
        const std::map<int,int> expected_changes{{8,1},{10,10},{11,1},{16,10},{20,1},{22,1},{23,1}};
        for(const auto& node:latest.contract.tasks.at(1).nodes) {
            if(node.second.resource!=frozen.contract.tasks.at(1).nodes.at(node.first).resource) {
                require(expected_changes.count(node.first)&&expected_changes.at(node.first)==node.second.resource,"v2 QHA SAR mapping change");
                ++mapping_changes;
            }
        }
        require(mapping_changes==7,"all seven v2 SAR changes loaded");
        std::ifstream rta_stream(latest_root/"runtime_interface.json");const auto latest_json=nlohmann::json::parse(rta_stream);
        require(latest_json.at("hard_rta").at("0").at("response_ticks")==11949 &&
            latest_json.at("hard_rta").at("1").at("response_ticks")==88384,"v2 RTA bounds, not old analysis");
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
        for(const auto& package:{root,latest_root,functional_root}) {
        require(std::filesystem::create_directory(scratch),"exclusive scratch");
        std::filesystem::copy(package,scratch,std::filesystem::copy_options::recursive);
        std::ofstream(scratch/"runtime_interface.json",std::ios::app) << ' ';
        bool rejected = false;
        try { chapter4::FrozenDeployment::load(scratch.string()); } catch (const std::exception&) { rejected = true; }
        require(rejected,"tampered payload rejected by pinned manifest");
        std::filesystem::copy_file(package/"runtime_interface.json",scratch/"runtime_interface.json",
                                   std::filesystem::copy_options::overwrite_existing);
        std::ofstream(scratch/"SHA256SUMS",std::ios::trunc).close();
        rejected=false;
        try { chapter4::FrozenDeployment::load(scratch.string()); } catch (const std::exception&) { rejected=true; }
        require(rejected,"truncated checksum list rejected even when payload bytes are unchanged");
        std::filesystem::remove_all(scratch);
        }
        std::cout << "FROZEN_DEPLOYMENT_PASS v1 79/v2 92 SHA payloads; QHA/91834 72ee495fa78ee209; v2 seven mapping changes and RTA/path budgets; independent dual Soft\n";
        return 0;
    } catch (const std::exception& error) {
        if (!scratch.empty()) std::filesystem::remove_all(scratch);
        std::cerr << error.what() << '\n'; return 1;
    }
}
