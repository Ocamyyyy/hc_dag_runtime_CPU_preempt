#include "scheduling/formal_scheduler.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace chapter4 {
namespace {
void validate(const Contract& contract, const SoftQueues& queues, const PolicyWeights& weights) {
    for (double value : {weights.aoi, weights.progress, weights.queue, weights.reuse, weights.reconfiguration, weights.occupancy})
        if (!std::isfinite(value) || value < 0) throw std::invalid_argument("invalid policy weight");
    std::set<Ref> seen;
    for (const auto& queue : queues) {
        const auto& task = contract.tasks.at(queue.first.first);
        const auto& node = task.nodes.at(queue.first.second);
        if (task.hard) throw std::invalid_argument("Hard node in Soft ready queue");
        for (const auto& ready : queue.second) {
            if (ready.node.task != task.id || ready.node.node != node.id || ready.node.job < 1 ||
                ready.release < 0 || ready.remaining <= 0 || ready.remaining > node.execution ||
                ready.completed_nodes >= task.nodes.size() || !seen.insert(ready.node).second)
                throw std::invalid_argument("invalid/duplicate Soft ready instance");
        }
    }
}
double ratio(double value, double maximum) { return maximum > 0 ? value / maximum : 0; }
double work(const Task& task) {
    double total = 0;
    for (const auto& entry : task.nodes) total += checked_add(entry.second.execution,entry.second.reconfiguration);
    return total;
}
double gain(const Task& task, const SoftReady& ready, bool cpu) {
    if ((cpu && ready.remaining != 1) || ready.completed_nodes + 1 != task.nodes.size() || !ready.latest_valid_release) return 0;
    return static_cast<double>(std::max<Tick>(0,ready.release-*ready.latest_valid_release));
}
struct Scored {
    SoftAction action;
    double aoi;
    double progress;
    double queue;
    Tick rec;
    Tick occupancy;
    bool requires_configuration{false};
};
}

SoftDecision FormalScheduler::select_cpu_fpga(const SoftQueues& queues, const std::set<int>& idle,
    const std::map<int,std::string>& resident, bool rec_idle, const PolicyWeights& weights,bool preemptible_cpu) const {
    validate(contract_,queues,weights);
    ++utility_calls_;
    SoftDecision decision;
    if (!soft_enabled()&&!(preemptible_cpu&&soft_cpu_enabled())) return decision;
    std::vector<Scored> cpu, fpga;
    double cpu_aoi = 0, cpu_queue = 0, cpu_work = 0;
    double fpga_aoi = 0, fpga_queue = 0, fpga_occupancy = 0, rec_max = 0, max_batch = 0;
    for (const auto& entry : contract_.tasks) if (!entry.second.hard) for (const auto& node : entry.second.nodes) {
        if (node.second.type == NodeType::CPU) cpu_work = std::max(cpu_work,double(node.second.execution));
        if (node.second.type == NodeType::FPGA) rec_max = std::max(rec_max,double(node.second.reconfiguration));
    }
    for (const auto& entry : queues) {
        const auto& task = contract_.tasks.at(entry.first.first);
        const auto& node = task.nodes.at(entry.first.second);
        if (node.type == NodeType::CPU) cpu_queue = std::max(cpu_queue,double(entry.second.size()));
        if (entry.second.empty()) continue;
        const auto& ready = entry.second.front();
        if (node.type == NodeType::CPU) {
            const double aoi = gain(task,ready,true);
            for (int resource : contract_.cpus) if (idle.count(resource)) {
                if(node.resource>=0&&node.resource!=resource)continue;
                SoftAction action;
                action.type = NodeType::CPU; action.resource = resource; action.instances.push_back(ready.node);
                cpu.push_back({action,aoi,node.execution/work(task),double(entry.second.size()),0,ready.remaining});
                cpu_aoi = std::max(cpu_aoi,aoi);
            }
        } else if (node.type == NodeType::FPGA && soft_enabled() && idle.count(node.resource)) {
            const auto current = resident.find(node.resource);
            const bool requires = current == resident.end() || current->second != node.rm;
            if (requires && !rec_idle) continue;
            const Tick rec = requires ? node.reconfiguration : 0;
            std::vector<Ref> instances;
            double aoi = 0;
            Tick occupancy = rec;
            for (const auto& item : entry.second) {
                occupancy = checked_add(occupancy,node.execution);
                instances.push_back(item.node);
                aoi += gain(task,item,false);
                const auto admission = assess({ActionKind::Fpga,node.resource,occupancy,rec});
                if (!admission.accepted) continue;
                SoftAction action;
                action.type = NodeType::FPGA; action.resource = node.resource;
                action.instances = instances; action.admission = admission;
                fpga.push_back({std::move(action),aoi,checked_add(node.execution,node.reconfiguration)/work(task),double(entry.second.size()),rec,occupancy,requires});
                fpga_aoi = std::max(fpga_aoi,aoi);
                fpga_queue = std::max(fpga_queue,double(entry.second.size()));
                fpga_occupancy = std::max(fpga_occupancy,double(occupancy));
                max_batch = std::max(max_batch,double(instances.size()));
            }
        }
    }
    for (auto& item : cpu) item.action.score = weights.aoi*ratio(item.aoi,cpu_aoi) + weights.progress*item.progress +
        weights.queue*ratio(item.queue,cpu_queue) - weights.occupancy*ratio(double(item.occupancy),cpu_work);
    std::set<Ref> selected;
    auto cpus = contract_.cpus;
    std::sort(cpus.begin(),cpus.end());
    for (int resource : cpus) {
        const Scored* best = nullptr;
        for (const auto& item : cpu) {
            if (item.action.resource != resource || selected.count(item.action.instances.front())) continue;
            if (!best || item.action.score > best->action.score ||
                (item.action.score == best->action.score && item.action.instances.front() < best->action.instances.front())) best = &item;
        }
        if (best) { decision.cpu.push_back(best->action); selected.insert(best->action.instances.front()); }
    }
    const Scored* best = nullptr;
    const auto key = [](const Scored& item) {
        const auto ref = item.action.instances.front();
        return std::make_tuple(item.action.score,item.action.instances.size(),-ref.task,-ref.node,-item.action.resource);
    };
    for (auto& item : fpga) {
        const double batch_gain = std::log1p(double(item.action.instances.size())) / std::log1p(max_batch);
        item.action.score = weights.aoi*ratio(item.aoi,fpga_aoi) + weights.progress*item.progress*batch_gain +
            weights.queue*ratio(item.queue,fpga_queue) + weights.reuse*(item.requires_configuration ? 0 : 1) -
            weights.reconfiguration*ratio(double(item.rec),rec_max) - weights.occupancy*ratio(double(item.occupancy),fpga_occupancy);
        if (!best || key(item) > key(*best)) best = &item;
    }
    if (best) decision.fpga = best->action;
    return decision;
}

std::optional<SoftAction> FormalScheduler::select_npu(const SoftQueues& queues, const std::set<int>& idle,
    const PolicyWeights& weights) const {
    ++utility_calls_;
    validate(contract_,queues,weights);
    if (!soft_enabled()) return std::nullopt;
    std::vector<Scored> candidates;
    double max_gain = 0, max_queue = 0, max_cost = 0;
    for (const auto& entry : queues) {
        const auto& task = contract_.tasks.at(entry.first.first);
        const auto& node = task.nodes.at(entry.first.second);
        if (node.type != NodeType::NPU || entry.second.empty() || !idle.count(node.resource)) continue;
        const auto admission = assess({ActionKind::Npu,node.resource,node.execution,0});
        if (!admission.accepted) continue;
        const auto& ready = entry.second.front();
        const double aoi = gain(task,ready,false);
        SoftAction action;
        action.type = NodeType::NPU; action.resource = node.resource;
        action.instances = {ready.node}; action.admission = admission;
        candidates.push_back({std::move(action),aoi,node.execution/work(task),double(entry.second.size()),0,node.execution});
        max_gain = std::max(max_gain,aoi); max_queue = std::max(max_queue,double(entry.second.size()));
        max_cost = std::max(max_cost,double(node.execution));
    }
    const Scored* best = nullptr;
    for (auto& item : candidates) {
        item.action.score = weights.aoi*ratio(item.aoi,max_gain) + weights.progress*item.progress +
            weights.queue*ratio(item.queue,max_queue) - weights.occupancy*ratio(double(item.occupancy),max_cost);
        if (!best || item.action.score > best->action.score ||
            (item.action.score == best->action.score && item.action.instances.front() < best->action.instances.front())) best = &item;
    }
    return best ? std::optional<SoftAction>(best->action) : std::nullopt;
}
}
