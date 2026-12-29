#include "runtime/runtime_manager.h"
#include "icraft-xir/utils/json.hpp"
#include <chrono>
#include <map>
#include <ostream>
#include <set>
#include <stdexcept>

namespace {
nlohmann::json runtime_row(const RuntimeTraceRecord& event, int64_t epoch, bool formal) {
    using Json = nlohmann::json;
    return Json{{"schema","runtime-event-v2"}, {"clock","steady_clock_us"},
        {"experiment_epoch_monotonic_us",epoch}, {"time_us",event.monotonic_us-epoch},
        {"start_us",event.start_monotonic_us ? Json(event.start_monotonic_us-epoch) : Json(nullptr)},
        {"end_us",event.finish_monotonic_us ? Json(event.finish_monotonic_us-epoch) : Json(nullptr)},
        {"event",event.event}, {"task_id",event.task_id}, {"job_id",event.job_id},
        {"node_id",event.node_id}, {"request_id",event.request_id}, {"resource_id",event.resource_id},
        {"monotonic_us",event.monotonic_us}, {"conservative_execution_us",event.conservative_execution_us},
        {"start_monotonic_us",event.start_monotonic_us}, {"finish_monotonic_us",event.finish_monotonic_us},
        {"actual_cpu_core",event.actual_cpu_core}, {"driver_cpu_core",event.driver_cpu_core},
        {"tags",event.tags}, {"actual_occupancy_us",event.actual_occupancy_us},
        {"processor_service_us",event.processor_service_us}, {"error_code",event.error_code},
        {"detail",event.detail}, {"formal_scheduler_dispatch",formal}};
}
}

void RuntimeManager::set_trace_archive(std::shared_ptr<TraceArchive> archive) {
    if (running_ || thread_.joinable()) throw std::logic_error("configure archive before Runtime start");
    if (!archive || archive->stats().closed) throw std::invalid_argument("open trace archive required");
    trace_archive_ = std::move(archive);
    if (formal_) {
        const std::weak_ptr<TraceArchive> weak = trace_archive_;
        formal_->set_trace_sink([weak](std::string row) {
            if (const auto sink = weak.lock()) sink->append(std::move(row));
        });
    }
}

void RuntimeManager::set_history_limits(size_t trace_capacity, size_t outcome_capacity) {
    if (running_ || thread_.joinable() || !trace_capacity || !outcome_capacity)
        throw std::invalid_argument("positive history capacities required before start");
    trace_capacity_ = trace_capacity;
    outcome_capacity_ = outcome_capacity;
}

uint64_t RuntimeManager::trace_history_evictions() const {
    std::lock_guard<std::mutex> lock(trace_mutex_);
    return trace_evictions_;
}

std::optional<std::string> RuntimeManager::submit_soft_job(
    std::shared_ptr<const TaskTemplate> task,
    std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>> payloads,
    std::shared_ptr<const ExecutionPayload> input_context) {
    if (!task || task->criticality != Criticality::LO || task->task_id.empty() ||
        task->nodes.empty() || task->period_us <= 0 || task->deadline_us < 0) return std::nullopt;
    auto prototype = std::make_shared<TaskTemplate>(*task);
    std::map<std::string, std::set<std::string>> predecessors, successors;
    for (const auto& node : prototype->nodes) {
        if (node.node_id.empty() || node.task_id != prototype->task_id || predecessors.count(node.node_id)) return std::nullopt;
        const auto payload = payloads.find(node.node_id);
        if ((payload == payloads.end() || !payload->second) && !input_context) return std::nullopt;
        predecessors[node.node_id] = {node.predecessors.begin(),node.predecessors.end()};
        successors[node.node_id] = {node.successors.begin(),node.successors.end()};
        if (predecessors[node.node_id].size() != node.predecessors.size() ||
            successors[node.node_id].size() != node.successors.size()) return std::nullopt;
    }
    std::set<std::pair<std::string,std::string>> edges;
    for (const auto& entry : predecessors) for (const auto& previous : entry.second) {
        if (!successors.count(previous) || !successors.at(previous).count(entry.first)) return std::nullopt;
        edges.emplace(previous,entry.first);
    }
    for (const auto& entry : successors) for (const auto& next : entry.second)
        if (!predecessors.count(next) || !predecessors.at(next).count(entry.first)) return std::nullopt;
    if (edges != std::set<std::pair<std::string,std::string>>(prototype->edges.begin(),prototype->edges.end()) ||
        edges.size() != prototype->edges.size()) return std::nullopt;
    std::vector<std::string> ready;
    for (const auto& entry : predecessors) if (entry.second.empty()) ready.push_back(entry.first);
    size_t visited = 0;
    while (!ready.empty()) {
        const auto node = ready.back(); ready.pop_back(); ++visited;
        for (const auto& next : successors.at(node)) {
            predecessors.at(next).erase(node);
            if (predecessors.at(next).empty()) ready.push_back(next);
        }
    }
    if (visited != prototype->nodes.size()) return std::nullopt;
    RuntimeEvent event;
    event.type = EventType::JOB_RELEASE;
    event.job_id = prototype->task_id + ":external:" + std::to_string(next_external_job_.fetch_add(1));
    event.task_template = std::move(prototype);
    event.node_payloads = std::move(payloads);
    event.execution_payload = std::move(input_context);
    event.timestamp_us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    std::string identity;
    {
        std::lock_guard<std::mutex> lock(eq_mutex_);
        if (!running_) return std::nullopt;
        while (!seen_release_ids_.insert(event.job_id).second)
            event.job_id = event.task_template->task_id + ":external:" + std::to_string(next_external_job_.fetch_add(1));
        identity = event.job_id;
        eq_.push(std::move(event));
    }
    eq_cv_.notify_one();
    return identity;
}

void RuntimeManager::record_trace(RuntimeTraceRecord record) {
    std::lock_guard<std::mutex> lock(trace_mutex_);
    if (trace_archive_) trace_archive_->append(runtime_row(record,start_time_us_,bool(formal_)).dump());
    if (trace_.size() >= trace_capacity_) { trace_.pop_front(); ++trace_evictions_; }
    trace_.push_back(std::move(record));
}

std::vector<RuntimeTraceRecord> RuntimeManager::trace_snapshot() const {
    std::lock_guard<std::mutex> lock(trace_mutex_);
    return {trace_.begin(),trace_.end()};
}

void RuntimeManager::write_trace(std::ostream& output) const {
    for (const auto& event : trace_snapshot())
        output << runtime_row(event,start_time_us_,bool(formal_)).dump() << '\n';
}
