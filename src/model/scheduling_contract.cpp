#include "model/scheduling_contract.h"
#include "icraft-xir/utils/json.hpp"
#include <algorithm>
#include <cmath>
#include <climits>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <filesystem>
#include <functional>
#include <limits>
#include <stdexcept>
#include <unistd.h>

extern "C" int sha256_fd(int, char[65]);

namespace chapter4 {
namespace {
using Json = nlohmann::json;

Tick integer(const Json& value) {
    if (!value.is_number_integer() ||
        (value.is_number_unsigned() && value.get<uint64_t>() > uint64_t(INT64_MAX)))
        throw std::invalid_argument("integer tick required");
    const auto result = value.get<Tick>();
    if (result < 0 || result > INT64_MAX / 16)
        throw std::invalid_argument("tick out of supported range");
    return result;
}

bool digest(const std::string& value) {
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](char character) {
        return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
    });
}

NodeType node_type(const std::string& value) {
    if (value == "cpu") return NodeType::CPU;
    if (value == "fpga") return NodeType::FPGA;
    if (value == "npu") return NodeType::NPU;
    throw std::invalid_argument("unsupported scheduling node type");
}

int identifier(const Json& value) {
    const auto number = integer(value);
    if (number > INT_MAX) throw std::invalid_argument("identifier overflow");
    return static_cast<int>(number);
}
}

Tick checked_add(Tick left, Tick right) {
    if (left < 0 || right < 0 || left > INT64_MAX - right)
        throw std::overflow_error("scheduling time overflow");
    return left + right;
}

unsigned release_count(const Task& task, bool single_job, Tick window_end) {
    if(task.period<=0 || task.offset<0 || window_end<=0)throw std::invalid_argument("invalid release horizon");
    const auto count=task.offset>=window_end?0:single_job?1:1+(window_end-1-task.offset)/task.period;
    if(count>INT_MAX)throw std::invalid_argument("release count exceeds timer capacity");
    return static_cast<unsigned>(count);
}

Tick Node::minimum_occupancy() const {
    return checked_add(minimum_execution.value_or(execution),
        type == NodeType::FPGA ? minimum_reconfiguration.value_or(reconfiguration) : 0);
}

void validate_reserved_demands(const Contract& contract,const std::string& filename,const std::map<int,std::string>& applications){
    std::ifstream stream(filename);if(!stream)throw std::invalid_argument("missing calibration parameters");
    const auto parameters=Json::parse(stream);
    if(parameters.at("unit")!="ns" || contract.tick_ns<=0)throw std::invalid_argument("calibration unit must be ns");
    const auto ticks=[&](const Json& value){const auto ns=integer(value);return ns/contract.tick_ns+(ns%contract.tick_ns!=0);};
    for(const auto& task:contract.tasks)for(const auto& entry:task.second.nodes){
        const auto& node=entry.second;const auto& application=applications.at(task.first);
        std::vector<int> resources=node.resource<0?contract.cpus:std::vector<int>{node.resource};
        Tick expected=0;
        for(int resource:resources){
            const auto resource_name=std::string(node.type==NodeType::CPU?"CPU":node.type==NodeType::FPGA?"RP":"NPU")+
                (node.type==NodeType::CPU?std::to_string(resource):node.type==NodeType::FPGA?std::to_string(resource-10):"");
            bool found=false;
            for(const auto& parameter:parameters.at("parameter_classes"))if(parameter.at("application")==application && parameter.at("resource")==resource_name){
                const auto aliases=parameter.at("node_aliases").get<std::vector<std::string>>();
                if(std::find(aliases.begin(),aliases.end(),node.external_id)==aliases.end())continue;
                if(found)throw std::invalid_argument("duplicate calibration parameter");
                found=true;expected=std::max(expected,ticks(parameter.at("proposed_scheduling_demand_ns")));
            }
            if(!found)throw std::invalid_argument("missing calibrated node/resource: "+application+":"+node.external_id+":"+resource_name);
        }
        if(node.execution!=expected)throw std::invalid_argument("reserved execution mismatch: "+application+":"+node.external_id+" frozen="+std::to_string(node.execution)+" calibrated="+std::to_string(expected));
        if(node.type==NodeType::FPGA){
            bool found=false;
            for(const auto& parameter:parameters.at("DPR"))if(parameter.at("resource")=="RP"+std::to_string(node.resource-10) && parameter.at("RM")==node.rm){
                if(found || node.reconfiguration!=ticks(parameter.at("proposed_scheduling_demand_ns")))throw std::invalid_argument("reserved DPR mismatch: "+node.external_id);
                found=true;
            }
            if(!found)throw std::invalid_argument("missing calibrated DPR target");
        }
    }
}

void Task::analyze() {
    if (id < 0 || period <= 0 || offset < 0 || nodes.empty() || nodes.size() > 4096 ||
        (hard && (!deadline || *deadline <= 0 || priority != id)))
        throw std::invalid_argument("invalid task identity/timing/Hard priority");
    order.clear(); paths.clear(); est.clear(); lst.clear();
    std::map<int, size_t> degree;
    std::map<int, std::vector<int>> successors;
    std::deque<int> ready;
    for (const auto& entry : nodes) {
        const auto& node = entry.second;
        if (entry.first != node.id || node.execution <= 0 || node.reconfiguration < 0 ||
            (node.minimum_execution && (*node.minimum_execution < 0 || *node.minimum_execution > node.execution)) ||
            (node.minimum_reconfiguration && (*node.minimum_reconfiguration < 0 || *node.minimum_reconfiguration > node.reconfiguration)) ||
            (node.type != NodeType::FPGA && (node.reconfiguration || !node.rm.empty())) ||
            (node.type == NodeType::FPGA && node.rm.empty()))
            throw std::invalid_argument("invalid node demand or RM identity");
        std::set<int> unique;
        for (int predecessor : node.predecessors) {
            if (!nodes.count(predecessor) || !unique.insert(predecessor).second)
                throw std::invalid_argument("invalid/duplicate DAG predecessor");
            successors[predecessor].push_back(node.id);
        }
        degree[node.id] = node.predecessors.size();
        if (node.predecessors.empty()) ready.push_back(node.id);
    }
    while (!ready.empty()) {
        const int selected = ready.front(); ready.pop_front();
        order.push_back(selected);
        Tick earliest = 0;
        for (int predecessor : nodes.at(selected).predecessors)
            earliest = std::max(earliest, checked_add(est.at(predecessor), nodes.at(predecessor).minimum_occupancy()));
        est[selected] = earliest;
        for (int successor : successors[selected]) if (--degree[successor] == 0) ready.push_back(successor);
    }
    if (order.size() != nodes.size()) throw std::invalid_argument("cyclic DAG");
    std::map<int, Tick> suffix;
    for (auto iterator = order.rbegin(); iterator != order.rend(); ++iterator) {
        Tick tail = 0;
        for (int successor : successors[*iterator]) tail = std::max(tail, suffix.at(successor));
        suffix[*iterator] = checked_add(nodes.at(*iterator).minimum_occupancy(), tail);
        if (deadline) lst[*iterator] = *deadline - suffix.at(*iterator);
    }
    std::vector<int> prefix;
    std::function<void(int)> visit = [&](int node_id) {
        prefix.push_back(node_id);
        if (successors[node_id].empty()) {
            if (paths.size() >= 16384) throw std::invalid_argument("path enumeration limit exceeded");
            paths.emplace(static_cast<int>(paths.size()), prefix);
        } else for (int successor : successors[node_id]) visit(successor);
        prefix.pop_back();
    };
    for (const auto& entry : nodes) if (entry.second.predecessors.empty()) visit(entry.first);
}

Contract Contract::load(const std::string& path, const std::string& expected_sha256,
                        const std::map<int,std::string>& instance_names) {
    if (!digest(expected_sha256)) throw std::invalid_argument("explicit file SHA256 required");
    const int descriptor = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (descriptor < 0) throw std::runtime_error("cannot open runtime handoff");
    char actual[65]{};
    const int hash_status = sha256_fd(descriptor, actual);
    close(descriptor);
    if (hash_status || actual != expected_sha256) throw std::invalid_argument("handoff file SHA256 mismatch");
    std::ifstream input(path);
    const auto root = Json::parse(input);
    if (root.at("schema") != "chapter4-runtime-manager-v1" ||
        root.at("soft_npu_admission") != "UNIFIED_WAIT_WINDOW_RESERVATION_V1" ||
        (root.at("parameter_status") != "ENGINEERING_ASSUMPTION" && root.at("parameter_status") != "TEST_ONLY") ||
        root.at("protocol").at("order") != Json({"completion", "release", "hard_dispatch", "soft_fpga", "soft_npu"}))
        throw std::invalid_argument("unsupported handoff protocol/status");
    Contract result;
    result.source_sha256 = actual;
    result.input_sha256 = root.at("input_sha256").get<std::string>();
    result.parameter_version = root.at("parameter_version").get<std::string>();
    result.deployment_status = root.value("deployment_status", "NOT_APPROVED");
    if (!digest(result.input_sha256) || result.parameter_version.empty()) throw std::invalid_argument("invalid handoff identity");
    result.tick_ns = integer(root.at("tick_ns"));
    if (!result.tick_ns) throw std::invalid_argument("zero tick scale");
    const auto& resources = root.at("resources");
    result.cpus = resources.at("cpu").get<std::vector<int>>();
    result.rps = resources.at("rp").get<std::vector<int>>();
    result.npus = resources.at("npu").get<std::vector<int>>();
    result.rec = identifier(resources.at("rec"));
    std::set<int> unique_resources{result.rec};
    for (const auto* group : {&result.cpus, &result.rps, &result.npus})
        for (int resource : *group)
            if (resource < 0 || !unique_resources.insert(resource).second)
                throw std::invalid_argument("overlapping resource identity");
    if (result.cpus.size() != 2 || result.rps.empty() || result.npus.empty())
        throw std::invalid_argument("handoff requires two compute CPUs, RP and NPU");
    for (int resource : result.rps)
        result.initial_rm[resource] = root.at("initial_rp_state").at(std::to_string(resource)).get<std::string>();
    const auto add_task = [&](const Json& source, bool hard) {
        Task task;
        task.hard = hard;
        task.id = identifier(source.at(hard ? "id" : "task_id"));
        task.priority = hard ? identifier(source.at("priority")) : task.id;
        task.period = integer(source.at(hard ? "T" : "period_ticks"));
        task.offset = integer(source.at(hard ? "O" : "offset_ticks"));
        if (hard) task.deadline = integer(source.at("D"));
        for (const auto& prototype : root.at("task_contracts")) {
            if (instance_names.empty() ? prototype.at("priority") == task.priority :
                prototype.at("name") == instance_names.at(task.id)) {
                task.name = prototype.at("name").get<std::string>();
                if (integer(prototype.at("period_ticks")) != task.period ||
                    integer(prototype.at("offset_ticks")) != task.offset)
                    throw std::invalid_argument("task timing differs from contract");
                if (!prototype.at("deadline_ticks").is_null()) {
                    const auto deadline = integer(prototype.at("deadline_ticks"));
                    if (hard && task.deadline != deadline) throw std::invalid_argument("deadline mismatch");
                    task.deadline = deadline;
                }
            }
        }
        if (task.name.empty()) throw std::invalid_argument("missing task contract");
        if (task.name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") != std::string::npos)
            throw std::invalid_argument("unsafe task contract name");
        for (const auto& item : source.at("nodes")) {
            Node node;
            node.id = identifier(item.at(hard ? "id" : "node_id"));
            node.external_id = root.at("external_node_ids").at(std::to_string(task.id) + ":" + std::to_string(node.id)).get<std::string>();
            node.type = node_type(item.at("type").get<std::string>());
            const auto& mapped = item.at(hard ? "map" : "resource");
            node.resource = mapped.is_null() ? -1 : identifier(mapped);
            node.execution = integer(item.at(hard ? "e" : "execution_ticks"));
            node.reconfiguration = integer(item.at(hard ? "r" : "reconfiguration_ticks"));
            if (hard && item.contains("minimum_e") && !item.at("minimum_e").is_null()) node.minimum_execution = integer(item.at("minimum_e"));
            if (hard && item.contains("minimum_r") && !item.at("minimum_r").is_null()) node.minimum_reconfiguration = integer(item.at("minimum_r"));
            const auto& bitstream = item.at(hard ? "bit" : "bitstream");
            if (!bitstream.is_null()) node.rm = bitstream.is_string() ? bitstream.get<std::string>() : bitstream.dump();
            node.predecessors = item.at(hard ? "pred" : "predecessors").get<std::vector<int>>();
            const auto& legal = node.type == NodeType::CPU ? result.cpus : node.type == NodeType::FPGA ? result.rps : result.npus;
            if (!(node.resource == -1 && !hard && node.type == NodeType::CPU) &&
                std::find(legal.begin(), legal.end(), node.resource) == legal.end())
                throw std::invalid_argument("illegal node resource");
            if (hard) {
                bool qualified = false;
                for (const auto& capability : root.at("capabilities")) {
                    if (capability.at("task_id") != task.id || capability.at("node_id") != node.id) continue;
                    const auto allowed = capability.at("allowed_resources").get<std::vector<int>>();
                    if (std::find(allowed.begin(),allowed.end(),node.resource) == allowed.end()) break;
                    const auto& parameters = capability.at("resource_overrides").at(std::to_string(node.resource));
                    qualified = integer(parameters.at("execution_time")) == node.execution &&
                        integer(parameters.at("reconfiguration_time")) == node.reconfiguration &&
                        parameters.at("bitstream") == bitstream &&
                        (!node.minimum_execution || integer(parameters.at("minimum_execution_time")) == *node.minimum_execution) &&
                        (!node.minimum_reconfiguration || integer(parameters.at("minimum_reconfiguration_time")) == *node.minimum_reconfiguration);
                }
                if (!qualified) throw std::invalid_argument("mapping differs from capability/demand contract");
            }
            if (!task.nodes.emplace(node.id, std::move(node)).second) throw std::invalid_argument("duplicate node");
        }
        task.analyze();
        for (const auto& prototype : root.at("task_contracts")) if (prototype.at("name") == task.name) {
            const auto graph_path = std::filesystem::path(path).parent_path() /
                (instance_names.empty() ? std::filesystem::path("contracts")/task.name/"graph.json" :
                 std::filesystem::path(prototype.at("graph_contract").at("path").get<std::string>()));
            const int graph_file = open(graph_path.c_str(),O_RDONLY|O_CLOEXEC);
            if (graph_file < 0) throw std::invalid_argument("missing localized graph contract");
            char graph_sha[65]{};
            const int graph_status = sha256_fd(graph_file,graph_sha);
            close(graph_file);
            if (graph_status || prototype.at("graph_contract").at("sha256") != graph_sha)
                throw std::invalid_argument("localized graph SHA256 mismatch");
            std::set<std::pair<std::string, std::string>> expected, actual_edges;
            for (const auto& edge : prototype.at("edges")) expected.emplace(edge.at(0).get<std::string>(), edge.at(1).get<std::string>());
            std::set<std::string> names;
            for (const auto& node : task.nodes) {
                if (!names.insert(node.second.external_id).second) throw std::invalid_argument("duplicate external node");
                for (int predecessor : node.second.predecessors)
                    actual_edges.emplace(task.nodes.at(predecessor).external_id, node.second.external_id);
            }
            if (expected != actual_edges || prototype.at("nodes").size() != task.nodes.size())
                throw std::invalid_argument("DAG differs from task contract");
        }
        if (hard) {
            const auto& analysis = root.at("hard_rta").at(std::to_string(task.id));
            const auto response = analysis.at("response_ticks").get<double>();
            if (!std::isfinite(response) || response < 0 || response > *task.deadline)
                throw std::invalid_argument("Hard response bound exceeds deadline");
            for (const auto& path_entry : task.paths) {
                const auto key = std::to_string(path_entry.first);
                const auto& path = analysis.at("paths").at(key);
                const double slack = analysis.at("path_slacks_ticks").at(key).get<double>();
                const double path_response = path.at("response_ticks").get<double>();
                Tick path_demand = 0;
                for (int node_id : path_entry.second) path_demand = checked_add(path_demand,
                    checked_add(task.nodes.at(node_id).execution,task.nodes.at(node_id).reconfiguration));
                if (!std::isfinite(slack) || slack < 0 || path.at("node_ids").get<std::vector<int>>() != path_entry.second ||
                    !std::isfinite(path_response) || path_response < path_demand ||
                    std::abs(path_response + slack - *task.deadline) > 1e-9 ||
                    std::abs(path.at("initial_slack_ticks").get<double>() - slack) > 1e-9)
                    throw std::invalid_argument("invalid RTA path/slack");
                task.initial_slack[path_entry.first] = slack;
            }
            if (analysis.at("paths").size() != task.paths.size()) throw std::invalid_argument("RTA path count mismatch");
        }
        if (!result.tasks.emplace(task.id, std::move(task)).second) throw std::invalid_argument("duplicate task");
    };
    for (const auto& item : root.at("hard_tasks")) add_task(item, true);
    for (const auto& item : root.at("soft_tasks")) add_task(item, false);
    return result;
}

TaskTemplate instantiate_template(const Contract& contract, int task_id,
    const std::map<std::string,ExecutionBinding>& bindings) {
    const auto& task = contract.tasks.at(task_id);
    if (contract.tick_ns <= 0 || contract.tick_ns % 1000) throw std::invalid_argument("Runtime microsecond scale cannot represent contract tick exactly");
    const auto microseconds = [&](Tick ticks) {
        const Tick scale = contract.tick_ns / 1000;
        if (ticks < 0 || ticks > INT64_MAX / scale) throw std::overflow_error("Runtime tick conversion overflow");
        return ticks * scale;
    };
    TaskTemplate result{};
    result.task_id = task.name; result.task_priority = task.priority;
    result.criticality = task.hard ? Criticality::HI : Criticality::LO;
    result.period_us = microseconds(task.period); result.offset_us = microseconds(task.offset);
    result.deadline_us = task.deadline ? microseconds(*task.deadline) : 0;
    if (bindings.size() != task.nodes.size()) throw std::invalid_argument("every application node requires an explicit execution binding");
    for (const auto& entry : task.nodes) {
        const auto& node = entry.second;
        const auto& binding = bindings.at(node.external_id);
        if (binding.function_id < 0 || (node.type == NodeType::CPU && binding.physical_cpu < 0) ||
            (node.type == NodeType::FPGA && (binding.rp_id < 0 || binding.configuration_id < 0)) ||
            (node.type != NodeType::FPGA && (binding.rp_id != -1 || binding.configuration_id != -1)))
            throw std::invalid_argument("incomplete or inconsistent application execution binding");
        NodeTemplate prototype{};
        prototype.node_id = node.external_id; prototype.task_id = task.name; prototype.node_type = node.type;
        prototype.function_id = binding.function_id; prototype.assigned_cpu_core = binding.physical_cpu;
        prototype.assigned_resource_id = node.resource;
        if (node.type == NodeType::CPU && node.resource == -1) {
            if (std::find(contract.cpus.begin(),contract.cpus.end(),binding.selected_cpu_resource) == contract.cpus.end())
                throw std::invalid_argument("dynamic Soft CPU placement needs explicit Scheduler selection");
            prototype.assigned_resource_id = binding.selected_cpu_resource;
        }
        prototype.assigned_region_id = binding.rp_id; prototype.configuration_id = binding.configuration_id;
        const auto execution = microseconds(node.execution);
        if (execution > INT_MAX) throw std::overflow_error("legacy NodeTemplate WCET field overflow");
        prototype.wcet_us = static_cast<int>(execution);
        prototype.accel_exec_us = node.type == NodeType::CPU ? 0 : prototype.wcet_us;
        prototype.conservative_reconfiguration_us = microseconds(node.reconfiguration);
        for (int predecessor : node.predecessors) {
            const auto& name = task.nodes.at(predecessor).external_id;
            prototype.predecessors.push_back(name);
            result.edges.emplace_back(name,node.external_id);
        }
        for (const auto& successor : task.nodes)
            if (std::find(successor.second.predecessors.begin(),successor.second.predecessors.end(),node.id) != successor.second.predecessors.end())
                prototype.successors.push_back(successor.second.external_id);
        result.nodes.push_back(std::move(prototype));
    }
    return result;
}
}
