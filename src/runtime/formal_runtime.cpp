#include "runtime/runtime_manager.h"
#include "runtime/dispatcher.h"
#include <algorithm>
#include <stdexcept>

void RuntimeManager::set_formal_scheduler(std::shared_ptr<chapter4::FormalScheduler> scheduler,
                                          chapter4::PolicyWeights weights) {
    if (running_ || !scheduler || scheduler->contract().tick_ns <= 0 || scheduler->contract().tick_ns%1000)
        throw std::invalid_argument("install formal scheduler before start with a microsecond-representable clock");
    formal_ = std::move(scheduler);
    formal_weights_ = weights;
    scheduler_.reset();
}

void RuntimeManager::write_formal_trace(std::ostream& output) const {
    if (running_ || thread_.joinable()) throw std::logic_error("stop Runtime before exporting the formal ledger");
    if (formal_) formal_->write_trace(output);
}

chapter4::Tick RuntimeManager::formal_tick() const {
    return now_us()/(formal_->contract().tick_ns/1000);
}

std::optional<chapter4::Ref> RuntimeManager::formal_ref(const NodeInstance& node) const {
    const auto job = formal_refs_.find(node.job_id);
    if (job == formal_refs_.end()) return {};
    for (const auto& entry : formal_->contract().tasks.at(job->second.task).nodes)
        if (entry.second.external_id == node.node_id)
            return chapter4::Ref{job->second.task,job->second.job,entry.first};
    return {};
}

bool RuntimeManager::formal_release(JobInstance& job) {
    try {
        const chapter4::Task* task = nullptr;
        for (const auto& entry : formal_->contract().tasks)
            if (entry.second.name == job.task_id) task = &entry.second;
        if (!task || task->nodes.size() != job.node_instances.size() ||
            task->hard != (job.tmpl->criticality == Criticality::HI))
            throw std::invalid_argument("Job does not match formal task contract");
        for (const auto& entry : task->nodes) {
            const auto& node = entry.second;
            const auto* prototype = job.tmpl->find_node(node.external_id);
            if (!prototype || prototype->node_type != node.type ||
                (node.resource >= 0 && prototype->assigned_resource_id != node.resource))
                throw std::invalid_argument("node execution binding differs from formal contract");
            std::set<std::string> expected;
            for (int predecessor : node.predecessors) expected.insert(task->nodes.at(predecessor).external_id);
            if (expected != std::set<std::string>(prototype->predecessors.begin(),prototype->predecessors.end()))
                throw std::invalid_argument("execution graph differs from formal graph");
            if (node.type == NodeType::CPU &&
                !dispatcher_->supports_preemption(prototype->assigned_resource_id,prototype->function_id))
                throw std::invalid_argument("CPU function lacks enabled safe-point preemption");
        }
        const auto release = job.release_time_us/(formal_->contract().tick_ns/1000);
        if (task->hard && (release < task->offset || (release-task->offset)%task->period ||
                          !formal_releases_.insert({task->id,release}).second))
            throw std::invalid_argument("Hard release must preserve periodic identity");
        const auto sequence = ++formal_sequences_[task->id];
        formal_refs_[job.job_id] = {task->id,sequence,-1};
        if (task->hard) {
            chapter4::JobSnapshot snapshot;
            snapshot.task = task->id; snapshot.id = sequence; snapshot.release = release;
            formal_jobs_[{task->id,sequence}] = snapshot;
            formal_->materialize(task->id,release);
        }
        for (auto& entry : job.node_instances) {
            entry.second.trace.task_priority = task->hard ? task->id : 1000000+task->id;
            const auto ref = formal_ref(entry.second);
            formal_owners_[*ref] = {job.job_id,entry.first};
        }
        return true;
    } catch (const std::exception& error) {
        formal_->suspend_soft(error.what());
        record_trace({"FORMAL_BINDING_REJECTED",job.task_id,job.job_id,{},0,-1,
                      start_time_us_+now_us(),0,0,-1,0,error.what()});
        return false;
    }
}

void RuntimeManager::formal_plan() {
    const auto now = formal_tick();
    std::vector<chapter4::FixedOccupancy> fixed;
    for (const auto& entry : formal_devices_) {
        const auto& flight = entry.second;
        if (now > flight.end) formal_->suspend_soft("in-flight device exceeded conservative occupancy");
        const auto& task = formal_->contract().tasks.at(flight.ref.task);
        fixed.push_back({flight.resource,std::max(now+1,flight.end),
            flight.configuring ? std::max(now+1,flight.rec_end) : 0,
            task.hard ? std::optional<chapter4::Ref>(flight.ref) : std::nullopt});
    }
    formal_jobs_ = chapter4::predict_hard(formal_->contract(),formal_jobs_,now,fixed);
    formal_->update(formal_jobs_,now);
    record_trace({"PREDICTION_REPLAN",{},{},{},0,-1,start_time_us_+now_us()});
}

void RuntimeManager::formal_submitted(NodeInstance& node) {
    const auto ref = formal_ref(node);
    if (!ref || node.tmpl->node_type == NodeType::CPU) return;
    const auto& demand = formal_->contract().tasks.at(ref->task).nodes.at(ref->node);
    const auto now = formal_tick();
    formal_devices_[node.tmpl->assigned_resource_id] = {*ref,node.job_id,node.node_id,
        node.tmpl->assigned_resource_id,now,now+demand.execution,0,false};
    if (formal_->contract().tasks.at(ref->task).hard) {
        auto& prediction = formal_jobs_.at({ref->task,ref->job}).predictions[ref->node];
        prediction.device = chapter4::Interval{now,now+demand.execution}; prediction.config_end = now;
    }
}

bool RuntimeManager::formal_launch(NodeInstance* node, const std::optional<chapter4::SoftAction>& action) {
    const auto ref = *formal_ref(*node);
    const auto& demand = formal_->contract().tasks.at(ref.task).nodes.at(ref.node);
    const auto occupied = formal_devices_.find(node->tmpl->assigned_resource_id);
    if (occupied != formal_devices_.end() &&
        (!(occupied->second.ref == ref) || occupied->second.configuring)) return false;
    if (node->tmpl->node_type == NodeType::FPGA && node->tmpl->conservative_reconfiguration_us > 0 &&
        !formal_budgeted_.count(ref)) {
        if (std::any_of(formal_devices_.begin(),formal_devices_.end(),
            [](const auto& entry) { return entry.second.configuring; })) return false;
        const auto identity = next_configuration_id_++;
        const auto status = dispatcher_->configure(node,identity);
        if (status == ReconfigurationSubmitStatus::CONFIGURATION_PORT_BUSY || status == ReconfigurationSubmitStatus::RP_BUSY) return false;
        if (status != ReconfigurationSubmitStatus::ACCEPTED) {
            formal_->suspend_soft("CONFIG rejected");
            fail_job_submission(node,SubmitStatus::DRIVER_REJECTED); return false;
        }
        if (action && !formal_->commit(action->admission,"config-"+std::to_string(identity)))
            formal_->suspend_soft("accepted CONFIG without a valid admission transaction");
        formal_budgeted_.insert(ref);
        formal_configurations_[identity] = {node->job_id,node->node_id};
        const auto now = formal_tick();
        formal_devices_[demand.resource] = {ref,node->job_id,node->node_id,demand.resource,
            now,now+demand.reconfiguration+demand.execution,now+demand.reconfiguration,true};
        if (formal_->contract().tasks.at(ref.task).hard) {
            auto& prediction = formal_jobs_.at({ref.task,ref.job}).predictions[ref.node];
            prediction.device = chapter4::Interval{now,now+demand.reconfiguration+demand.execution};
            prediction.config_end = now+demand.reconfiguration;
        }
        record_trace({"CONFIG_BEGIN",node->tmpl->task_id,node->job_id,node->node_id,identity,
                      demand.resource,start_time_us_+now_us()});
        return true;
    }
    submit_node(node);
    if (node->state.load() != NodeState::DISPATCHED) return false;
    if (action && !formal_budgeted_.count(ref) &&
        !formal_->commit(action->admission,"execute-"+std::to_string(node->trace.request_id)))
        formal_->suspend_soft("accepted execution without a valid admission transaction");
    formal_budgeted_.insert(ref);
    return true;
}

void RuntimeManager::formal_configured(const RuntimeEvent& event) {
    if (!formal_ || !event.configuration_result) return;
    const auto& result = *event.configuration_result;
    const auto pending = formal_configurations_.find(result.configuration_request_id);
    if (pending == formal_configurations_.end() || pending->second != std::make_pair(event.job_id,event.node_id)) return;
    const auto job = active_jobs_.find(event.job_id);
    if (job == active_jobs_.end()) return;
    auto& node = job->second->node_instances.at(event.node_id);
    if (result.resource_id != node.tmpl->assigned_resource_id || result.rp_id != node.tmpl->assigned_region_id ||
        result.function_id != node.tmpl->function_id || result.bitstream_id != node.tmpl->configuration_id) return;
    formal_configurations_.erase(pending);
    const bool success = result.status == ReconfigurationStatus::SUCCEEDED;
    record_trace({success ? "CONFIG_COMPLETE" : "CONFIG_FAIL",job->second->task_id,event.job_id,event.node_id,
                  result.configuration_request_id,result.resource_id,result.end_time_us,0,result.actual_config_us,-1,result.error_code,
                  "configuration only; never advances DAG"});
    if (!success) {
        formal_devices_.erase(result.resource_id);
        formal_->suspend_soft("CONFIG failure");
        fail_job_submission(&node,SubmitStatus::RP_ERROR);
    } else if (job->second->state.load() == JobState::ACTIVE) {
        auto& flight = formal_devices_.at(result.resource_id);
        flight.configuring = false; flight.rec_end = 0;
    } else {
        formal_devices_.erase(result.resource_id);
        std::lock_guard<std::mutex> lock(jobs_mutex_);
        save_job_outcome(*job->second,job->second->state.load());
    }
}

void RuntimeManager::formal_progress(const RuntimeEvent& event) {
    if (!event.progress) return;
    const auto& progress = *event.progress;
    const auto flight = in_flight_executions_.find(progress.request_id);
    if (flight == in_flight_executions_.end() || flight->second.job_id != progress.job_id || flight->second.node_id != progress.node_id) return;
    auto& node = active_jobs_.at(event.job_id)->node_instances.at(event.node_id);
    if (node.tmpl->node_type != NodeType::CPU || progress.resource_id != node.tmpl->assigned_resource_id) return;
    const auto name = progress.kind == ExecutionProgressKind::START ? "NODE_START" :
        progress.kind == ExecutionProgressKind::PREEMPT ? "PREEMPT" : "RESUME";
    record_trace({name,node.tmpl->task_id,node.job_id,node.node_id,progress.request_id,progress.resource_id,
                  progress.monotonic_us,node.tmpl->wcet_us,0,progress.processor_service_us});
    if (!formal_) return;
    const auto ref = *formal_ref(node);
    const auto& task = formal_->contract().tasks.at(ref.task);
    if (task.hard) {
        const auto budget = task.nodes.at(ref.node).execution;
        auto& service = formal_jobs_.at({ref.task,ref.job}).cpu_service[ref.node];
        service = std::max(service,std::min(budget,progress.processor_service_us/(formal_->contract().tick_ns/1000)));
    }
}

void RuntimeManager::formal_completed(NodeInstance& node, bool success) {
    const auto ref = formal_ref(node);
    if (!ref) return;
    formal_devices_.erase(node.tmpl->assigned_resource_id);
    formal_budgeted_.erase(*ref);
    const auto& task = formal_->contract().tasks.at(ref->task);
    if (!success) { formal_->suspend_soft("accepted node failed; committed budgets remain consumed"); return; }
    if (task.hard) {
        formal_jobs_.at({ref->task,ref->job}).completed.insert(ref->node);
        const auto& demand = task.nodes.at(ref->node);
        const auto actual = node.tmpl->node_type == NodeType::CPU ? node.trace.processor_service_us : node.trace.total_node_us;
        const auto unit = formal_->contract().tick_ns/1000;
        if (actual >= 0) formal_->record_overrun(*ref,(actual+unit-1)/unit,demand.execution);
        record_trace({"SAVING_CANDIDATE_ONLY",task.name,node.job_id,node.node_id,node.trace.request_id,
                      node.tmpl->assigned_resource_id,node.trace.t_finish_us,node.tmpl->wcet_us,actual,-1,0,
                      "no safety certificate; never credited to admission"});
        if (demand.minimum_execution && actual >= 0 && actual < *demand.minimum_execution*unit)
            formal_->suspend_soft("actual execution below imported minimum; no variable-duration certificate");
    }
}

void RuntimeManager::formal_dispatch() {
    std::vector<std::pair<std::string,std::string>> configured;
    for (const auto& entry : formal_devices_)
        if (!entry.second.configuring) configured.emplace_back(entry.second.job_id,entry.second.node_id);
    for (const auto& owner : configured) {
        const auto job = active_jobs_.find(owner.first);
        if (job != active_jobs_.end() && job->second->state.load() == JobState::ACTIVE) {
            auto& node = job->second->node_instances.at(owner.second);
            if (node.state.load() == NodeState::READY) formal_launch(&node);
        }
    }
    formal_plan();
    std::map<chapter4::Ref,NodeInstance*> ready;
    chapter4::SoftQueues soft;
    std::set<int> idle;
    for (const auto* resources : {&formal_->contract().cpus,&formal_->contract().rps,&formal_->contract().npus})
        for (int resource : *resources) if (!formal_devices_.count(resource)) idle.insert(resource);
    for (const auto& job : active_jobs_) {
        if (job.second->state.load() != JobState::ACTIVE || !admitted_jobs_.count(job.first) || !formal_refs_.count(job.first)) continue;
        for (auto& entry : job.second->node_instances) {
            auto& node = entry.second;
            if (node.state.load() != NodeState::READY) continue;
            const auto ref = *formal_ref(node);
            const auto& task = formal_->contract().tasks.at(ref.task);
            ready[ref] = &node;
            if (!task.hard) soft[{ref.task,ref.node}].push_back({ref,job.second->release_time_us/(formal_->contract().tick_ns/1000),
                task.nodes.at(ref.node).execution,static_cast<unsigned>(job.second->completed_nodes.load()),{}});
        }
    }
    for (const auto& entry : ready) {
        if (!formal_->contract().tasks.at(entry.first.task).hard) continue;
        auto* node = entry.second;
        const int resource = node->tmpl->assigned_resource_id;
        if (!idle.count(resource)) continue;
        formal_launch(node); idle.erase(resource);
    }
    formal_plan();
    for (const auto& job : active_jobs_) for (const auto& entry : job.second->node_instances)
        if (entry.second.state.load() == NodeState::DISPATCHED && entry.second.tmpl->node_type == NodeType::CPU)
            idle.erase(entry.second.tmpl->assigned_resource_id);
    const auto decision = formal_->select_cpu_fpga(soft,idle,{},
        std::none_of(formal_devices_.begin(),formal_devices_.end(),[](const auto& entry) { return entry.second.configuring; }),formal_weights_);
    for (const auto& action : decision.cpu) {
        auto* node = ready.at(action.instances.front());
        if (node->tmpl->assigned_resource_id == action.resource) formal_launch(node);
    }
    if (decision.fpga) {
        if (decision.fpga->instances.size() == 1) formal_launch(ready.at(decision.fpga->instances.front()),decision.fpga);
        else formal_->suspend_soft("multi-Job batch transaction is not qualified; no partial batch dispatch");
    }
    formal_plan(); idle.clear();
    for (int resource : formal_->contract().npus) if (!formal_devices_.count(resource)) idle.insert(resource);
    const auto npu = formal_->select_npu(soft,idle,formal_weights_);
    if (npu) formal_launch(ready.at(npu->instances.front()),npu);
}
