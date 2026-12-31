#include "runtime/runtime_manager.h"
#include "runtime/dispatcher.h"
#include "runtime/runtime_diagnostics.h"
#include "backend/execution_payload.h"
#include <algorithm>
#include <stdexcept>

void RuntimeManager::set_formal_scheduler(std::shared_ptr<chapter4::FormalScheduler> scheduler,
                                          chapter4::PolicyWeights weights) {
    if (running_ || !scheduler || scheduler->contract().tick_ns <= 0 || scheduler->contract().tick_ns%1000)
        throw std::invalid_argument("install formal scheduler before start with a microsecond-representable clock");
    formal_ = std::move(scheduler);
    if (residency_ && !formal_->actual_feedback()) throw std::invalid_argument("RM reuse requires actual-feedback safety checks");
    formal_weights_ = weights;
    scheduler_.reset();
    if (trace_archive_) set_trace_archive(trace_archive_);
}

void RuntimeManager::write_formal_trace(std::ostream& output) const {
    if (running_ || thread_.joinable()) throw std::logic_error("stop Runtime before exporting the formal ledger");
    if (formal_) formal_->write_trace(output);
}

void RuntimeManager::set_configuration_reuse(std::vector<chapter4::ResidentIdentity> whitelist) {
    if (running_ || thread_.joinable() || !dispatcher_) throw std::logic_error("install residency before start, after Dispatcher");
    if (!formal_ || !formal_->actual_feedback()) throw std::invalid_argument("RM reuse cannot use frozen fixed-duration admission windows");
    for (const auto& target : whitelist)
        if (target.configuration_id < 0) throw std::invalid_argument("residency requires explicit configuration identity");
    residency_ = std::make_unique<chapter4::ResidencyLedger>(whitelist);
    residency_whitelist_ = std::move(whitelist);
    for (const auto& target : residency_whitelist_) {
        const auto state = dispatcher_->rp_state(target.resource,target.rp);
        if (state && state->state == RpState::READY && state->current_bitstream_id == target.configuration_id) {
            const auto identity = next_configuration_id_++;
            residency_->begin(identity,target,true);
            residency_->complete(identity,true,true);
        }
    }
}

std::optional<chapter4::ResidentIdentity> RuntimeManager::resident_target(const NodeInstance& node) const {
    for (const auto& identity : residency_whitelist_)
        if (identity.resource == node.execution_resource() && identity.rp == node.tmpl->assigned_region_id &&
            identity.configuration_id == node.tmpl->configuration_id) return identity;
    return {};
}

void RuntimeManager::refresh_residency() {
    formal_resident_.clear();
    if (!residency_) return;
    for (const auto& target : residency_whitelist_) {
        const auto state = dispatcher_->rp_state(target.resource,target.rp);
        if (!state || state->state == RpState::ERROR || state->state == RpState::UNCONFIGURED) {
            residency_->invalidate(target.resource,target.rp);
            confirmed_residency_.erase(target.resource);
            continue;
        }
        if (state->state == RpState::READY && state->current_bitstream_id == target.configuration_id &&
            residency_->reusable(target,true,true)) formal_resident_[target.resource] = target.rm;
    }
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
    hc_runtime_diagnostic("FORMAL_RELEASE_BEGIN",job.job_id.c_str());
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
                          !formal_->release_allowed(task->id,release) ||
                          (formal_releases_.count(task->id) && formal_releases_.at(task->id)>=release)))
            throw std::invalid_argument("Hard release must preserve periodic identity");
        if(task->hard)formal_releases_[task->id]=release;
        const auto sequence = ++formal_sequences_[task->id];
        formal_refs_[job.job_id] = {task->id,sequence,-1};
        if (task->hard) {
            chapter4::JobSnapshot snapshot;
            snapshot.task = task->id; snapshot.id = sequence; snapshot.release = release;
            formal_jobs_[{task->id,sequence}] = snapshot;
            usage_.peak_hard_predictions = std::max(usage_.peak_hard_predictions,formal_jobs_.size());
            formal_->materialize(task->id,release);
            hc_runtime_diagnostic("PATH_SLACK_MATERIALIZED",job.job_id.c_str());
        }
        for (auto& entry : job.node_instances) {
            entry.second.trace.task_priority = task->hard ? task->id : 1000000+task->id;
            const auto ref = formal_ref(entry.second);
            formal_owners_[*ref] = {job.job_id,entry.first};
        }
        hc_runtime_diagnostic("FORMAL_RELEASE_END",job.job_id.c_str());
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
    formal_->advance_clock(now);
    if(!formal_dirty_&&last_plan_tick_==now)return;
    if(!formal_dirty_ && std::none_of(formal_devices_.begin(),formal_devices_.end(),[&](const auto& entry){return now>(entry.second.configuring&&!entry.second.verifying?entry.second.rec_end:entry.second.end);} ))return;
    const bool changed=formal_dirty_;formal_dirty_=false;last_plan_tick_=now;
    std::vector<chapter4::FixedOccupancy> fixed;
    std::set<int> reference_tail_resources;
    for (const auto& entry : formal_devices_) {
        const auto& flight = entry.second;
        bool api_finished=false;
        if(uses_logical_budgets()) {
            if(flight.configuring) {
                for(const auto& configuration:formal_configurations_)
                    if(configuration.second==std::make_pair(flight.job_id,flight.node_id) && physical_configuration_seen_.count(configuration.first))api_finished=true;
            } else {
                const auto owner=active_jobs_.find(flight.job_id);
                if(owner!=active_jobs_.end())api_finished=physical_execution_seen_.count(owner->second->node_instances.at(flight.node_id).trace.request_id)>0;
            }
        }
        if (now > (flight.configuring&&!flight.verifying?flight.rec_end:flight.end) && !api_finished) {
            const auto& demand=formal_->contract().tasks.at(flight.ref.task).nodes.at(flight.ref.node);
            if(flight.awaits_api_start)formal_->suspend_soft("Device API start delayed; shared wait remains unbounded");
            else if(formal_->contract().tasks.at(flight.ref.task).hard)
                formal_->record_overrun(flight.ref,now-flight.start,flight.configuring?demand.reconfiguration:demand.execution,flight.configuring);
            else if(formal_->actual_feedback())formal_->suspend_soft("Soft accelerator exceeded admitted occupancy; remaining nonpreemptive bound unknown");
        }
        const auto& task = formal_->contract().tasks.at(flight.ref.task);
        const auto batch = formal_batches_.find(flight.resource);
        const auto end = batch == formal_batches_.end() ? flight.end : std::max(flight.end,batch->second.end);
        const auto& owner=*active_jobs_.at(flight.job_id);
        const bool reference_tail=reference_dependencies_released_.count(owner.node_instances.at(flight.node_id).trace.request_id)>0;
        if(reference_tail)reference_tail_resources.insert(flight.resource);
        fixed.push_back({flight.resource,std::max(now+1,end),
            flight.configuring && !flight.verifying ? std::max(now+1,flight.rec_end) : 0,
            task.hard&&!reference_tail ? std::optional<chapter4::Ref>(flight.ref) : std::nullopt});
    }
    for (const auto& entry : formal_batches_) if (!formal_devices_.count(entry.first))
        fixed.push_back({entry.first,std::max(now+1,entry.second.end),0,{}});
    const bool diagnose=!first_prediction_diagnosed_;
    first_prediction_diagnosed_=true;
    if(diagnose)hc_runtime_diagnostic("HARD_PREDICTION_BEGIN","");
    ++prediction_calls_;
    try{formal_jobs_ = chapter4::predict_hard(formal_->contract(),formal_jobs_,now,fixed);formal_->clear_prediction_failure();}
    catch(const std::exception& error){
        formal_->suspend_soft("Hard prediction infeasible; remaining upper demand not certified");
        record_trace({"PREDICTION_INFEASIBLE",{},{},{},0,-1,start_time_us_+now_us(),0,0,-1,0,error.what()});
    }
    formal_->update(formal_jobs_,now);
    if(diagnose)hc_runtime_diagnostic("HARD_PREDICTION_END","");
    if (formal_->actual_feedback()) {
        std::vector<chapter4::FixedOccupancy> soft;
        for (const auto& flight : fixed) if (!flight.hard_node&&!reference_tail_resources.count(flight.resource)) soft.push_back(flight);
        formal_->set_soft_occupancies(std::move(soft));
        if(reference_dependencies_released_.empty()){
            for (const auto& saving : pending_savings_) formal_->record_saving(saving);
            pending_savings_.clear();
        }
        const bool unknown_soft=std::any_of(formal_devices_.begin(),formal_devices_.end(),[&](const auto& entry){
            const auto& flight=entry.second;
            return !formal_->contract().tasks.at(flight.ref.task).hard && now>(flight.configuring&&!flight.verifying?flight.rec_end:flight.end);
        }) || std::any_of(formal_batches_.begin(),formal_batches_.end(),[&](const auto& entry){return !entry.second.members.empty() && now>entry.second.end;});
        if(!unknown_soft)formal_->clear_settled_soft_overrun();
    }
    const auto scale = formal_->contract().tick_ns/1000;
    for (const auto& job : formal_jobs_) for (const auto& prediction : job.second.predictions) {
        const auto owner = formal_owners_.find({job.second.task,job.second.id,prediction.first});
        if (owner == formal_owners_.end()) continue;
        auto& trace = active_jobs_.at(owner->second.first)->node_instances.at(owner->second.second).trace;
        if (trace.initial_planned_start_us >= 0) continue;
        const auto& plan = prediction.second;
        if (plan.cpu.empty() && !plan.device) continue;
        trace.initial_planned_start_us = (plan.device ? plan.device->start : plan.cpu.front().start)*scale;
        trace.initial_planned_end_us = (plan.device ? plan.device->end : plan.cpu.back().end)*scale;
        trace.initial_schedule_revision = formal_->revision();
        RuntimeTraceRecord record{"INITIAL_PREDICTION",active_jobs_.at(owner->second.first)->task_id,
            owner->second.first,owner->second.second,0,
            formal_->contract().tasks.at(job.second.task).nodes.at(prediction.first).resource,start_time_us_+now_us()};
        record.tags = {{"planned_start_us",std::to_string(trace.initial_planned_start_us)},
            {"planned_end_us",std::to_string(trace.initial_planned_end_us)},
            {"prediction_scope","JOB_RELEASE_SNAPSHOT_NOT_RTA_BOUND"},
            {"release_us",std::to_string(job.second.release*scale)},
            {"planned_configuration_start_us",std::to_string(plan.device&&plan.config_end>plan.device->start?plan.device->start*scale:-1)},
            {"planned_configuration_end_us",std::to_string(plan.device&&plan.config_end>plan.device->start?plan.config_end*scale:-1)},
            {"reserved_service_us",std::to_string(formal_->contract().tasks.at(job.second.task).nodes.at(prediction.first).execution*scale)},
            {"schedule_revision",std::to_string(trace.initial_schedule_revision)}};
        record_trace(std::move(record));
    }
    for(auto& entry:active_jobs_){auto& job=*entry.second;
        if(job.initial_prediction_archived||job.tmpl->criticality!=Criticality::HI)continue;
        int64_t finish=-1;bool complete=true;
        for(const auto& node:job.node_instances){const auto& trace=node.second.trace;
            if(trace.initial_planned_start_us<0)complete=false;finish=std::max(finish,trace.initial_planned_end_us);}
        if(!complete)continue;
        RuntimeTraceRecord record{"INITIAL_JOB_PREDICTION",job.task_id,job.job_id,{},0,-1,start_time_us_+now_us()};
        record.tags={{"release_us",std::to_string(job.release_time_us)},
            {"planned_finish_us",std::to_string(finish)},{"node_count",std::to_string(job.total_nodes)},
            {"schedule_revision",std::to_string(formal_->revision())},{"rta_response_bound","false"}};
        record_trace(std::move(record));job.initial_prediction_archived=true;
    }
    if((changed&&control_trace_dirty_)||last_plan_trace_tick_<0||now-last_plan_trace_tick_>=std::max<chapter4::Tick>(1,1000000000/formal_->contract().tick_ns)){
        record_trace({"PREDICTION_REPLAN",{},{},{},0,-1,start_time_us_+now_us()});last_plan_trace_tick_=now;
    }
}

void RuntimeManager::formal_submitted(NodeInstance& node) {
    formal_dirty_=true;
    const auto ref = formal_ref(node);
    if (!ref) return;
    const auto role=dispatcher_->rp_handoff_role(node);
    if(rp_phase_handoff_&&(role==RpHandoffRole::FRAME_SOURCE||role==RpHandoffRole::PARKABLE_SOURCE)){
        unsigned ready_peers=0;
        for(const auto& job:active_jobs_)for(const auto& entry:job.second->node_instances)
            if(entry.second.state.load()==NodeState::READY&&rp_handoff_compatible(role,dispatcher_->rp_handoff_role(entry.second)))++ready_peers;
        RuntimeTraceRecord window{"RP_HANDOFF_SOURCE_ACTIVE",node.tmpl->task_id,node.job_id,node.node_id,
            node.trace.request_id,node.execution_resource(),node.trace.t_dispatch_us};
        window.tags={{"ready_peer_count",std::to_string(ready_peers)},
            {"window_scope",role==RpHandoffRole::FRAME_SOURCE?"COMPLETE_FRAME_BOUNDARIES_ONLY":"PRESERVED_NMS_RX_WITH_GUARD2_3"},
            {"compute_overlap_proven","false"}};record_trace(std::move(window));
    }
    if (formal_->contract().tasks.at(ref->task).hard && node.trace.submitted_planned_start_us < 0 &&
        formal_jobs_.at({ref->task,ref->job}).predictions.count(ref->node)) {
        const auto& prediction = formal_jobs_.at({ref->task,ref->job}).predictions.at(ref->node);
        const auto scale = formal_->contract().tick_ns/1000;
        node.trace.submitted_planned_start_us = (prediction.device ? prediction.device->start : prediction.cpu.front().start)*scale;
        node.trace.submitted_planned_end_us = (prediction.device ? prediction.device->end : prediction.cpu.back().end)*scale;
        const auto& demand=formal_->contract().tasks.at(ref->task).nodes.at(ref->node);
        const auto admitted=node.trace.t_dispatch_us-start_time_us_;
        if(!prediction.device&&node.trace.submitted_planned_start_us<admitted){
            node.trace.submitted_planned_end_us+=admitted-node.trace.submitted_planned_start_us;
            node.trace.submitted_planned_start_us=admitted;
        }
        if(prediction.device){
            node.trace.submitted_planned_start_us=node.trace.t_dispatch_us-start_time_us_;
            node.trace.submitted_planned_end_us=node.trace.submitted_planned_start_us+demand.execution*scale;
        }
        node.trace.submitted_schedule_revision = formal_->revision();
        RuntimeTraceRecord record{"SUBMISSION_PREDICTION",node.tmpl->task_id,node.job_id,node.node_id,
            node.trace.request_id,node.execution_resource(),start_time_us_+now_us()};
        record.tags = {{"planned_start_us",std::to_string(node.trace.submitted_planned_start_us)},
            {"planned_end_us",std::to_string(node.trace.submitted_planned_end_us)},
            {"prediction_scope","LATEST_ELIGIBLE_SUBMISSION_NOT_INITIAL_OR_RTA_BOUND"},
            {"ready_us",std::to_string(node.trace.t_ready_us-start_time_us_)},
            {"received_cpu_service_us",std::to_string(std::max<int64_t>(0,node.trace.processor_service_us))},
            {"reserved_service_us",std::to_string(demand.execution*scale)},
            {"configuration_already_settled_or_reused",demand.type==NodeType::FPGA?"true":"not_applicable"},
            {"actual_configuration_us",std::to_string(node.trace.actual_configuration_us)},
            {"planned_transfer_subinterval","UNAVAILABLE_FULL_API_BUDGET_NOT_PURE_IP_TIME"},
            {"resident_rm",formal_resident_.count(node.execution_resource())?formal_resident_.at(node.execution_resource()):"UNCONFIRMED"},
            {"schedule_revision",std::to_string(node.trace.submitted_schedule_revision)}};
        record_trace(std::move(record));
    }
    if (node.tmpl->node_type == NodeType::CPU) return;
    const auto& demand = formal_->contract().tasks.at(ref->task).nodes.at(ref->node);
    const auto now = formal_tick();
    formal_devices_[node.tmpl->assigned_resource_id] = {*ref,node.job_id,node.node_id,
        node.tmpl->assigned_resource_id,now,now+demand.execution,0,false};
    if(node.execution_payload){const auto report=node.execution_payload->trace_tags.find("reports_device_api_start");
        formal_devices_[node.execution_resource()].awaits_api_start=formal_->actual_feedback()&&report!=node.execution_payload->trace_tags.end()&&report->second=="true";
    }
    if (formal_->contract().tasks.at(ref->task).hard) {
        auto& prediction = formal_jobs_.at({ref->task,ref->job}).predictions[ref->node];
        prediction.device = chapter4::Interval{now,now+demand.execution}; prediction.config_end = now;
    }
}

void RuntimeManager::formal_wait(NodeInstance& node,const std::string& reason){
    const auto ref=*formal_ref(node);auto found=formal_wait_reasons_.find(ref);
    if(found!=formal_wait_reasons_.end()&&found->second==reason)return;
    formal_wait_reasons_[ref]=reason;
    if(rp_phase_handoff_&&node.tmpl->node_type==NodeType::FPGA)for(const auto& active:formal_devices_){
        const auto job=active_jobs_.find(active.second.job_id);if(job==active_jobs_.end()||active.second.configuring)continue;
        const auto& source=job->second->node_instances.at(active.second.node_id);
        if(!rp_handoff_compatible(dispatcher_->rp_handoff_role(node),dispatcher_->rp_handoff_role(source)))continue;
        RuntimeTraceRecord waiting{"RP_HANDOFF_WAIT",node.tmpl->task_id,node.job_id,node.node_id,0,node.execution_resource(),start_time_us_+now_us()};
        waiting.tags={{"reason",reason},{"source_job_id",source.job_id},{"source_node_id",source.node_id},
            {"source_resource_id",std::to_string(source.execution_resource())},
            {"resident_rm",formal_resident_.count(node.execution_resource())?formal_resident_.at(node.execution_resource()):"UNCONFIRMED"}};
        record_trace(std::move(waiting));break;
    }
    const auto now=start_time_us_+now_us();
    RuntimeTraceRecord wait{"DEVICE_ADMISSION_WAIT",{},node.job_id,node.node_id,0,node.execution_resource(),now,0,0,-1,0,reason};
    wait.tags={{"reason",reason},{"npu_mode",npu_timing_?"timer":"real"},{"ready_to_now_us",std::to_string(std::max<int64_t>(0,now-node.trace.t_ready_us))}};
    record_trace(std::move(wait));
}

bool RuntimeManager::formal_launch(NodeInstance* node, const std::optional<chapter4::SoftAction>& action) {
    if(!reference_dependencies_released_.empty()&&node->tmpl->node_type!=NodeType::CPU){formal_wait(*node,"PHYSICAL_TAIL_PENDING");return false;}
    const auto ref = *formal_ref(*node);
    const auto& demand = formal_->contract().tasks.at(ref.task).nodes.at(ref.node);
    if(fft_npu_window_ && node->tmpl->node_type!=NodeType::CPU){
        const bool npu=node->tmpl->node_type==NodeType::NPU;
        const bool fft=!npu&&dispatcher_->supports_npu_compute_window(*node);
        if(npu&&!device_lease_job_.empty()&&device_lease_job_!=node->job_id)return false;
        for(const auto& active:formal_devices_){
            if(active.second.ref==ref)continue;
            const auto kind=formal_->contract().tasks.at(active.second.ref.task).nodes.at(active.second.ref.node).type;
            if(active.second.configuring||(!npu&&(!fft||kind!=NodeType::NPU)))return false;
            if(npu){
                if(kind!=NodeType::FPGA)return false;
                const auto owner=active_jobs_.find(active.second.job_id);
                if(owner==active_jobs_.end()||!dispatcher_->supports_npu_compute_window(
                    owner->second->node_instances.at(active.second.node_id)))return false;
            }
        }
    }
    bool phase_peer=false;
    if(rp_phase_handoff_ && node->tmpl->node_type==NodeType::FPGA)for(const auto& active:formal_devices_) {
        if(active.second.ref==ref)continue;
        const auto owner=active_jobs_.find(active.second.job_id);
        if(owner==active_jobs_.end()||active.second.configuring||active.first==node->execution_resource())continue;
        const auto& source=owner->second->node_instances.at(active.second.node_id);
        if(rp_handoff_compatible(dispatcher_->rp_handoff_role(*node),dispatcher_->rp_handoff_role(source))&&
           (node->trace.task_priority<=source.trace.task_priority||action.has_value()))phase_peer=true;
    }
    if(serial_device_domain_ && node->tmpl->node_type!=NodeType::CPU && !(npu_timing_&&node->tmpl->node_type==NodeType::NPU)){
        if(!device_lease_job_.empty() && device_lease_job_!=node->job_id){formal_wait(*node,"DEVICE_INPUT_LEASE_OWNED_BY_OTHER_JOB");return false;}
        for(const auto& active:formal_devices_){
            if(npu_timing_&&formal_->contract().tasks.at(active.second.ref.task).nodes.at(active.second.ref.node).type==NodeType::NPU)continue;
            if(!(active.second.ref==ref)){
                const auto owner=active_jobs_.find(active.second.job_id);
                const bool compatible=phase_peer&&!active.second.configuring&&owner!=active_jobs_.end()&&
                    active.first!=node->execution_resource()&&rp_handoff_compatible(dispatcher_->rp_handoff_role(*node),
                        dispatcher_->rp_handoff_role(owner->second->node_instances.at(active.second.node_id)));
                if(!compatible){formal_wait(*node,"PHYSICAL_SHARED_DEVICE_DOMAIN_BUSY");return false;}
            }
        }
    }
    const auto batch = formal_batches_.find(node->execution_resource());
    if (batch != formal_batches_.end() &&
        (batch->second.failed || batch->second.members.empty() || !(batch->second.members.front()==ref))) return false;
    const auto occupied = formal_devices_.find(node->tmpl->assigned_resource_id);
    if (occupied != formal_devices_.end() &&
        (!(occupied->second.ref == ref) || occupied->second.configuring)){formal_wait(*node,"RP_OR_NONPREEMPTIVE_RESOURCE_BUSY");return false;}
    const auto target = resident_target(*node);
    if (residency_ && node->tmpl->node_type == NodeType::FPGA && !target) {
        fail_job_submission(node,SubmitStatus::INVALID_REQUEST);
        return false;
    }
    const auto state = node->tmpl->node_type == NodeType::FPGA ? dispatcher_->rp_state(node->execution_resource(),node->tmpl->assigned_region_id) : std::nullopt;
    const bool reuse = residency_ && target && state && state->state == RpState::READY &&
        state->current_bitstream_id == target->configuration_id && residency_->reusable(*target,true,true);
    if(phase_peer&&!reuse){formal_wait(*node,"PHASE_PEER_REQUIRES_CONFIRMED_RESIDENT_RM_NO_CONCURRENT_CONFIG");return false;}
    if(fft_npu_window_ && node->tmpl->node_type==NodeType::FPGA && !formal_devices_.empty() && !reuse)return false;
    const bool confirmed=reuse&&confirmed_residency_.count(target->resource)&&confirmed_residency_.at(target->resource)==*target;
    if(reuse && verify_reuse_ && !confirmed && !phase_peer && !verified_reuse_.count(ref) && !formal_budgeted_.count(ref)){
        const auto identity=next_configuration_id_++;
        if(!dispatcher_->verify_residency(node,identity))return false;
        if(action)formal_commit_action(*action,"residency-"+std::to_string(identity));
        formal_configurations_[identity]={node->job_id,node->node_id};
        const auto now=formal_tick();
        formal_devices_[demand.resource]={ref,node->job_id,node->node_id,demand.resource,now,
            now+demand.reconfiguration+demand.execution,0,true,true};
        formal_dirty_=true;
        record_trace({"RESIDENCY_VERIFY_BEGIN",node->tmpl->task_id,node->job_id,node->node_id,identity,demand.resource,start_time_us_+now_us()});
        return true;
    }
    if (node->tmpl->node_type == NodeType::FPGA && node->tmpl->conservative_reconfiguration_us > 0 &&
        !formal_budgeted_.count(ref) && !reuse) {
        if (std::any_of(formal_devices_.begin(),formal_devices_.end(),
            [](const auto& entry) { return entry.second.configuring; })){formal_wait(*node,"SHARED_REC_BUSY");return false;}
        const auto identity = next_configuration_id_++;
        const auto status = dispatcher_->configure(node,identity);
        if (status == ReconfigurationSubmitStatus::CONFIGURATION_PORT_BUSY || status == ReconfigurationSubmitStatus::RP_BUSY) return false;
        if (status != ReconfigurationSubmitStatus::ACCEPTED) {
            if (residency_) residency_->invalidate(node->execution_resource(),node->tmpl->assigned_region_id);
            formal_->suspend_soft("CONFIG rejected");
            fail_job_submission(node,SubmitStatus::DRIVER_REJECTED); return false;
        }
        confirmed_residency_.erase(node->execution_resource());
        if (residency_) {
            if (!target) throw std::logic_error("accepted CONFIG outside resident whitelist");
            residency_->begin(identity,*target,true);
            residency_pending_[identity] = *target;
        }
        if (action) formal_commit_action(*action,"config-"+std::to_string(identity));
        node->trace.configuration_submit_us = start_time_us_+now_us();
        formal_dirty_=true;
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
    const bool reused_configuration=reuse && (!formal_budgeted_.count(ref) || verified_reuse_.count(ref));
    if (reused_configuration) {
        node->trace.planned_configuration_us = node->tmpl->conservative_reconfiguration_us;
        node->trace.actual_configuration_us = std::max<int64_t>(0,node->trace.actual_configuration_us);
    }
    node->trace.rp_transfer_granted=phase_peer&&action.has_value();
    submit_node(node);
    if (node->state.load() != NodeState::DISPATCHED) {
        if (node->state.load()==NodeState::FAILED) {
            formal_devices_.erase(node->execution_resource());
            if (batch!=formal_batches_.end()) batch->second.failed=true;
        }
        return false;
    }
    if(reused_configuration){
        if(formal_->contract().frozen_wait_window_feedback&&formal_->contract().tasks.at(ref.task).hard){
            const auto& demand=formal_->contract().tasks.at(ref.task).nodes.at(ref.node);
            formal_->settle_phase(ref,true,(node->trace.actual_configuration_us+formal_->contract().tick_ns/1000-1)/(formal_->contract().tick_ns/1000),demand.reconfiguration);
        }
        RuntimeTraceRecord reused{"CONFIG_REUSE",node->tmpl->task_id,node->job_id,node->node_id,node->trace.request_id,
            node->execution_resource(),start_time_us_+now_us(),node->tmpl->conservative_reconfiguration_us};
        reused.tags={{"rm",target->rm},{"bitstream_sha256",target->bitstream_sha256},
            {"configuration_id",std::to_string(target->configuration_id)},
            {"rp_id",std::to_string(target->rp)},{"rec_occupied","false"},{"accepted_execution","true"},
            {"residency_confirmation",confirmed?"CACHED_PHYSICAL_CONFIRMATION_NO_INTERVENING_CONFIG":phase_peer?"LAST_SUCCESSFUL_CONFIG_AND_READY_STATE_NO_TARGET_RECONFIGURATION":"ASYNC_LOCAL_DRAIN_CHECK"},
            {"hard",formal_->contract().tasks.at(ref.task).hard?"true":"false"}};
        record_trace(std::move(reused));
    }
    if (action && !formal_budgeted_.count(ref))
        formal_commit_action(*action,"execute-"+std::to_string(node->trace.request_id));
    formal_budgeted_.insert(ref);
    formal_wait_reasons_.erase(ref);
    verified_reuse_.erase(ref);
    if(!npu_timing_ && (serial_device_domain_||fft_npu_window_) && node->execution_payload){
        const auto lease=node->execution_payload->trace_tags.find("device_transaction");
        if(lease!=node->execution_payload->trace_tags.end() && lease->second=="begin")device_lease_job_=node->job_id;
    }
    return true;
}

void RuntimeManager::formal_verified(const RuntimeEvent& event){
    if(!event.residency_result)return;
    const auto pending=formal_configurations_.find(event.residency_request_id);
    if(pending==formal_configurations_.end() || pending->second!=std::make_pair(event.job_id,event.node_id))return;
    const auto job=active_jobs_.find(event.job_id);if(job==active_jobs_.end())return;
    auto& node=job->second->node_instances.at(event.node_id);
    const auto& result=*event.residency_result;
    const auto state=dispatcher_->rp_state(node.execution_resource(),node.tmpl->assigned_region_id);
    const bool success=result.success && state && state->state==RpState::READY && state->current_bitstream_id==node.tmpl->configuration_id;
    formal_configurations_.erase(pending);formal_devices_.erase(node.execution_resource());formal_dirty_=true;
    node.trace.actual_configuration_us=result.timing.api_start_us>0?result.timing.api_end_us-result.timing.api_start_us:result.end_time_us-result.start_time_us;
    node.trace.planned_configuration_us=node.tmpl->conservative_reconfiguration_us;
    RuntimeTraceRecord record{success?"RESIDENCY_VERIFY_COMPLETE":"RESIDENCY_VERIFY_FAIL",job->second->task_id,node.job_id,node.node_id,
        event.residency_request_id,node.execution_resource(),result.end_time_us,0,node.trace.actual_configuration_us,-1,result.error_code};
    record.start_monotonic_us=result.start_time_us;record.finish_monotonic_us=result.end_time_us;
    record.tags={{"actual_dpr","false"},{"rec_occupied","false"},{"configuration_id",std::to_string(node.tmpl->configuration_id)}};
    record_trace(std::move(record));
    if(success && job->second->state.load()==JobState::ACTIVE){
        verified_reuse_.insert(*formal_ref(node));
        const auto target=resident_target(node);if(target)confirmed_residency_[target->resource]=*target;
    }
    else{
        if(residency_)residency_->invalidate(node.execution_resource());
        confirmed_residency_.erase(node.execution_resource());
        fail_job_submission(&node,SubmitStatus::RP_ERROR);
    }
}

void RuntimeManager::formal_configured(const RuntimeEvent& event) {
    formal_dirty_=true;
    if (!formal_ || !event.configuration_result) return;
    const auto& result = *event.configuration_result;
    const auto pending = formal_configurations_.find(result.configuration_request_id);
    if (pending == formal_configurations_.end() || pending->second != std::make_pair(event.job_id,event.node_id)) return;
    const auto job = active_jobs_.find(event.job_id);
    if (job == active_jobs_.end()) return;
    auto& node = job->second->node_instances.at(event.node_id);
    if (result.resource_id != node.tmpl->assigned_resource_id || result.rp_id != node.tmpl->assigned_region_id ||
        result.function_id != node.tmpl->function_id || result.bitstream_id != node.tmpl->configuration_id) return;
    if (hold_configuration_result(event,node)) return;
    physical_configuration_seen_.erase(result.configuration_request_id);
    formal_configurations_.erase(pending);
    const bool success = result.status == ReconfigurationStatus::SUCCEEDED && !event.logical_cancelled;
    if (residency_ && residency_pending_.count(result.configuration_request_id)) {
        const auto state = dispatcher_->rp_state(result.resource_id,result.rp_id);
        residency_->complete(result.configuration_request_id,success,state && state->state == RpState::READY && state->current_bitstream_id == result.bitstream_id);
        const auto target=resident_target(node);
        if(success&&target&&state&&state->state==RpState::READY&&state->current_bitstream_id==target->configuration_id)
            confirmed_residency_[target->resource]=*target;
        else confirmed_residency_.erase(node.execution_resource());
        residency_pending_.erase(result.configuration_request_id);
    }
    const auto unit = formal_->contract().tick_ns/1000;
    node.trace.actual_configuration_us = result.timing.api_start_us>0 && result.timing.api_end_us>=result.timing.api_start_us ?
        result.timing.api_end_us-result.timing.api_start_us:result.actual_config_us;
    formal_->record_overrun(*formal_ref(node),(node.trace.actual_configuration_us+unit-1)/unit,
        formal_->contract().tasks.at(formal_ref(node)->task).nodes.at(formal_ref(node)->node).reconfiguration,true);
    if(success)formal_->settle_phase(*formal_ref(node),true,(node.trace.actual_configuration_us+unit-1)/unit,
        formal_->contract().tasks.at(formal_ref(node)->task).nodes.at(formal_ref(node)->node).reconfiguration);
    node.trace.planned_configuration_us = node.tmpl->conservative_reconfiguration_us;
    RuntimeTraceRecord record{event.logical_release ? (success ? "CONFIG_BUDGET_RELEASE" : "CONFIG_BUDGET_CANCELLED") :
        success ? "CONFIG_COMPLETE" : "CONFIG_FAIL",job->second->task_id,event.job_id,event.node_id,
                  result.configuration_request_id,result.resource_id,result.end_time_us,0,result.actual_config_us,-1,result.error_code,
                  "configuration only; never advances DAG"};
    record.start_monotonic_us = result.start_time_us;
    record.finish_monotonic_us = result.end_time_us;
    record.tags = {{"function_id",std::to_string(result.function_id)}, {"rp_id",std::to_string(result.rp_id)},
        {"bitstream_id",std::to_string(result.bitstream_id)},
        {"experimental_npu_dpr",result.experimental_npu_dpr?"true":"false"},
        {"npu_session_at_submit",result.npu_session_at_submit?"true":"false"},
        {"npu_call_active_at_submit",result.npu_call_active_at_submit?"true":"false"},
        {"physical_compute_configuration_overlap","NOT_ESTABLISHED"},
        {"logical_feedback_tick",std::to_string(formal_tick())},
        {"logical_start_us",std::to_string(node.trace.configuration_submit_us-start_time_us_)},
        {"logical_release_us",std::to_string(start_time_us_+now_us()-start_time_us_)},
        {"planned_configuration_us",std::to_string(node.tmpl->conservative_reconfiguration_us)}};
    const auto configuration_timing=execution_timing_tags(result.timing);
    record.tags.insert(configuration_timing.begin(),configuration_timing.end());
    record_trace(std::move(record));
    if (!success) {
        const auto batch = formal_batches_.find(result.resource_id);
        if (batch!=formal_batches_.end()) batch->second.failed=true;
        formal_devices_.erase(result.resource_id);
        formal_->suspend_soft("CONFIG failure");
        fail_job_submission(&node,event.logical_cancelled ? SubmitStatus::SHUTTING_DOWN : SubmitStatus::RP_ERROR);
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
    if (event.job_id != progress.job_id || event.node_id != progress.node_id || progress.processor_service_us<0) return;
    const auto flight = in_flight_executions_.find(progress.request_id);
    if (flight == in_flight_executions_.end() || flight->second.job_id != progress.job_id || flight->second.node_id != progress.node_id) return;
    if(progress.kind>=ExecutionProgressKind::TRANSFER_BOUNDARY) {
        const auto owner=active_jobs_.find(event.job_id);
        if(owner==active_jobs_.end()||progress.resource_id!=owner->second->node_instances.at(event.node_id).execution_resource()||
           progress.monotonic_us<start_time_us_||progress.monotonic_us>start_time_us_+now_us())return;
        static const char* names[]={"DMA_FRAME_BOUNDARY","TRANSFER_ACQUIRED","TRANSFER_RELEASED","NMS_PARKED","NMS_RESUMED","WRITER_COMPLETE"};
        const auto index=static_cast<unsigned>(progress.kind)-static_cast<unsigned>(ExecutionProgressKind::TRANSFER_BOUNDARY);
        if(index<6){RuntimeTraceRecord record{names[index],{},progress.job_id,progress.node_id,progress.request_id,progress.resource_id,progress.monotonic_us};
            record.tags={{"phase_scope",progress.phase_detail},{"rp_ownership_retained","true"},{"compute_overlap_proven","false"}};
            record_trace(std::move(record));}
        return;
    }
    auto& node = active_jobs_.at(event.job_id)->node_instances.at(event.node_id);
    if(progress.resource_id!=node.execution_resource())return;
    if(progress.kind==ExecutionProgressKind::DEVICE_API_START){
        if(!formal_||node.tmpl->node_type==NodeType::CPU||progress.monotonic_us<start_time_us_||progress.monotonic_us>start_time_us_+now_us())return;
        auto flight=formal_devices_.find(progress.resource_id);
        if(flight==formal_devices_.end()||flight->second.configuring||!flight->second.awaits_api_start)return;
        const auto unit=formal_->contract().tick_ns/1000;
        const auto start=(progress.monotonic_us-start_time_us_+unit-1)/unit;
        flight->second.start=start;flight->second.end=start+formal_->contract().tasks.at(flight->second.ref.task).nodes.at(flight->second.ref.node).execution;
        flight->second.awaits_api_start=false;formal_dirty_=true;
        if(std::none_of(formal_devices_.begin(),formal_devices_.end(),[](const auto& entry){return entry.second.awaits_api_start;}))formal_->clear_device_start_wait();
        record_trace({"DEVICE_API_START",node.tmpl->task_id,node.job_id,node.node_id,progress.request_id,progress.resource_id,progress.monotonic_us});
        return;
    }
    if(progress.kind==ExecutionProgressKind::COMPUTE_COMPLETE){
        if(progress.monotonic_us<start_time_us_+active_jobs_.at(event.job_id)->release_time_us||progress.monotonic_us>start_time_us_+now_us()||compute_completed_us_.count(progress.request_id))return;
        compute_completed_us_[progress.request_id]=progress.monotonic_us;
        RuntimeTraceRecord computed{"COMPUTE_COMPLETE",node.tmpl->task_id,node.job_id,node.node_id,progress.request_id,progress.resource_id,progress.monotonic_us};
        computed.tags["physical_resources_released"]="false";record_trace(std::move(computed));
        const auto data=std::dynamic_pointer_cast<const InvocationPayload>(node.execution_payload);
        auto& job=*active_jobs_.at(event.job_id);
        if(!data||!data->reference_driven||uses_logical_budgets()||job.state.load()!=JobState::ACTIVE||node.tmpl->node_type!=NodeType::NPU)return;
        for(const auto& next:node.tmpl->successors){
            const auto input=std::dynamic_pointer_cast<const InvocationPayload>(job.node_instances.at(next).execution_payload);
            if(!input||!input->reference_driven||input->inputs.empty())return;
            for(const auto& view:input->inputs)if(!view.storage||!view.storage->read_only()||!view.storage->backing_unchanged())return;
        }
        reference_dependencies_released_.insert(progress.request_id);
        const auto ref=formal_ref(node);
        if(formal_&&ref&&formal_->contract().tasks.at(ref->task).hard)formal_jobs_.at({ref->task,ref->job}).completed.insert(ref->node);
        for(auto* next:advance_dag(job,node.node_id,start_time_us_+now_us(),false,true)){
            RuntimeTraceRecord ready{"NODE_READY",next->tmpl->task_id,next->job_id,next->node_id,0,next->execution_resource(),next->trace.t_ready_us};
            ready.tags["input_source"]="VERIFIED_REFERENCE_AFTER_REAL_COMPUTE";ready.tags["producer_resources_released"]="false";
            record_trace(std::move(ready));enqueue_node(next);
        }
        formal_dirty_=true;control_trace_dirty_=true;
        record_trace({"REFERENCE_DEPENDENCIES_RELEASED",node.tmpl->task_id,node.job_id,node.node_id,progress.request_id,node.execution_resource(),start_time_us_+now_us()});
        return;
    }
    if (node.tmpl->node_type != NodeType::CPU) return;
    if(formal_ && progress.kind==ExecutionProgressKind::SERVICE){
        const auto ref=*formal_ref(node);const auto unit=formal_->contract().tick_ns/1000;
        const auto service=progress.processor_service_us/unit;
        if(formal_service_[ref]==service)return;
        formal_service_[ref]=service;
    }
    if(progress.kind!=ExecutionProgressKind::SERVICE&&progress.kind!=ExecutionProgressKind::LOGICAL_SERVICE)formal_dirty_=true;
    const bool logical = progress.logical_service_us >= 0;
    if (logical && !uses_logical_budgets()) return;
    if (logical) node.trace.logical_service_us = std::max(node.trace.logical_service_us,progress.logical_service_us);
    const auto name = progress.kind == ExecutionProgressKind::START ? "NODE_START" :
        progress.kind == ExecutionProgressKind::PREEMPT ? "PREEMPT" :
        progress.kind == ExecutionProgressKind::RESUME ? "RESUME" :
        progress.kind == ExecutionProgressKind::LOGICAL_BEGIN ? "CPU_LOGICAL_BEGIN" :
        progress.kind == ExecutionProgressKind::LOGICAL_PREEMPT ? "CPU_LOGICAL_PREEMPT" :
        progress.kind == ExecutionProgressKind::LOGICAL_RESUME ? "CPU_LOGICAL_RESUME" :
        progress.kind == ExecutionProgressKind::LOGICAL_COMPLETE ? "CPU_LOGICAL_COMPLETE" :
        progress.kind == ExecutionProgressKind::LOGICAL_CANCELLED ? "CPU_LOGICAL_CANCELLED" :
        logical ? "CPU_LOGICAL_SERVICE" : "CPU_SERVICE";
    RuntimeTraceRecord report{name,node.tmpl->task_id,node.job_id,node.node_id,progress.request_id,progress.resource_id,
                             progress.monotonic_us,node.tmpl->wcet_us,0,progress.processor_service_us};
    report.tags["remaining_cpu_service_us"] = std::to_string(std::max<int64_t>(0,node.tmpl->wcet_us-progress.processor_service_us));
    if (logical) report.tags["logical_service_us"] = std::to_string(progress.logical_service_us);
    const bool service_only=progress.kind==ExecutionProgressKind::SERVICE||progress.kind==ExecutionProgressKind::LOGICAL_SERVICE;
    if(!service_only||progress.monotonic_us-last_service_trace_us_[progress.request_id]>=10000){
        report.tags["service_snapshot_interval_us"]="10000";
        record_trace(std::move(report));last_service_trace_us_[progress.request_id]=progress.monotonic_us;
    }
    if (!formal_) return;
    const auto ref = *formal_ref(node);
    const auto& task = formal_->contract().tasks.at(ref.task);
    if (task.hard) {
        const auto budget = task.nodes.at(ref.node).execution;
        const auto unit = formal_->contract().tick_ns/1000;
        const bool enabled=formal_->soft_enabled();
        formal_->record_overrun(ref,(progress.processor_service_us+unit-1)/unit,budget);
        if(enabled!=formal_->soft_enabled())formal_dirty_=true;
        auto& service = formal_jobs_.at({ref.task,ref.job}).cpu_service[ref.node];
        const auto received = logical ? progress.logical_service_us : progress.processor_service_us;
        const auto limit = logical && progress.kind != ExecutionProgressKind::LOGICAL_COMPLETE ? std::max<chapter4::Tick>(0,budget-1) : budget;
        service = std::max(service,std::min(limit,received/unit));
    }
    if (progress.kind == ExecutionProgressKind::LOGICAL_COMPLETE || progress.kind == ExecutionProgressKind::LOGICAL_CANCELLED) {
        cpu_budget_ready_[progress.request_id] = progress.kind == ExecutionProgressKind::LOGICAL_CANCELLED;
        const auto pending = physical_completions_.find(progress.request_id);
        if (pending != physical_completions_.end()) {
            auto released = std::move(pending->second);
            physical_completions_.erase(pending);
            released.logical_release = true;
            released.logical_cancelled = cpu_budget_ready_.at(progress.request_id);
            released.timestamp_us = progress.monotonic_us;
            handle_node_complete(released);
        }
    }
}

void RuntimeManager::formal_completed(NodeInstance& node, bool success) {
    formal_dirty_=true;
    const auto ref = formal_ref(node);
    if (!ref) return;
    formal_devices_.erase(node.tmpl->assigned_resource_id);
    if(!npu_timing_ && (serial_device_domain_||fft_npu_window_) && node.job_id==device_lease_job_ && node.execution_payload){
        const auto lease=node.execution_payload->trace_tags.find("device_transaction");
        if(!success || (lease!=node.execution_payload->trace_tags.end() && lease->second=="end"))device_lease_job_.clear();
    }
    formal_budgeted_.erase(*ref);
    formal_wait_reasons_.erase(*ref);
    const auto batch = formal_batches_.find(node.execution_resource());
    if (batch!=formal_batches_.end()) {
        if (batch->second.members.empty() || !(batch->second.members.front()==*ref)) {
            formal_->suspend_soft("batch completion does not match current member");
            batch->second.failed=true;
        } else {
            batch->second.members.pop_front();
            if (!success) batch->second.failed=true;
            record_trace({success ? "BATCH_MEMBER_COMPLETE" : "BATCH_MEMBER_FAIL",node.tmpl->task_id,node.job_id,node.node_id,
                batch->second.identity,node.execution_resource(),node.trace.t_finish_us});
        }
    }
    const auto& task = formal_->contract().tasks.at(ref->task);
    if (!success) { formal_->suspend_soft("accepted node failed; committed budgets remain consumed"); return; }
    if (task.hard) {
        formal_jobs_.at({ref->task,ref->job}).completed.insert(ref->node);
        const auto& demand = task.nodes.at(ref->node);
        const auto actual = node.tmpl->node_type == NodeType::CPU ? node.trace.processor_service_us :
            node.trace.device_api_us>=0?node.trace.device_api_us:node.trace.total_node_us;
        const auto unit = formal_->contract().tick_ns/1000;
        if (actual >= 0) formal_->record_overrun(*ref,(actual+unit-1)/unit,demand.execution);
        record_trace({"SAVING_CANDIDATE_ONLY",task.name,node.job_id,node.node_id,node.trace.request_id,
                      node.tmpl->assigned_resource_id,node.trace.t_finish_us,node.tmpl->wcet_us,actual,-1,0,
                      "no safety certificate; never credited to admission"});
        if (formal_->actual_feedback()) pending_savings_.push_back({*ref,demand.execution,
            actual >= 0 ? (actual+unit-1)/unit : demand.execution,demand.reconfiguration,
            (node.trace.actual_configuration_us+unit-1)/unit,true,actual >= 0,
            node.tmpl->node_type == NodeType::FPGA});
        else if (!uses_logical_budgets() && demand.minimum_execution && actual >= 0 && actual < *demand.minimum_execution*unit)
            formal_->suspend_soft("actual execution below imported minimum; no variable-duration certificate");
    }
}

int64_t RuntimeManager::next_formal_boundary_us() const{
    const auto now=now_us(),unit=formal_->contract().tick_ns/1000;
    int64_t next=0;
    const auto include=[&](int64_t relative){if(relative>now&&(!next||relative<next))next=relative;};
    std::set<chapter4::Tick> durations{0};
    for(const auto& task:formal_->contract().tasks)if(!task.second.hard)for(const auto& node:task.second.nodes)
        if(node.second.type!=NodeType::CPU){durations.insert(node.second.execution);durations.insert(node.second.execution+node.second.reconfiguration);}
    for(const auto& job:formal_jobs_){
        const auto& task=formal_->contract().tasks.at(job.second.task);
        include((job.second.release+*task.deadline+1)*unit);
        for(const auto& entry:job.second.predictions){
            if(job.second.completed.count(entry.first))continue;
            for(const auto& interval:entry.second.cpu){include(interval.start*unit);include(interval.end*unit);}
            if(entry.second.device){include(entry.second.device->start*unit);include(entry.second.device->end*unit);}
        }
        for(const auto& window:chapter4::waiting_windows(task,&job.second,job.second.release,now/unit))for(const auto duration:durations){
            include((window.second.start-duration)*unit);include((window.second.end-duration)*unit);
            if(window.second.start>now/unit)include((window.second.start-duration+1)*unit);
            include((window.second.end-duration+1)*unit);
        }
    }
    for(const auto& entry:formal_->contract().tasks)if(entry.second.hard){
        const auto& task=entry.second;
        const auto tick=now/unit;
        const auto release=tick<task.offset?task.offset:task.offset+((tick-task.offset)/task.period+1)*task.period;
        if(!formal_->release_allowed(task.id,release))continue;
        include(release*unit);
        for(const auto& window:chapter4::waiting_windows(task,nullptr,release,tick))for(const auto duration:durations){
            include((window.second.start-duration)*unit);include((window.second.end-duration)*unit);
        }
    }
    for(const auto& device:formal_devices_){
        const auto boundary=(device.second.configuring&&!device.second.verifying?device.second.rec_end:device.second.end)+1;
        include(boundary*unit);
        if(boundary*unit<=now)include((now/10000+1)*10000);
    }
    for(const auto& batch:formal_batches_)include((batch.second.end+1)*unit);
    return next?start_time_us_+next:0;
}

void RuntimeManager::formal_dispatch() {
    if(uses_logical_budgets())drain_budget_boundaries();
    formal_continue_batches();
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
    refresh_residency();
    std::map<chapter4::Ref,NodeInstance*> ready;
    chapter4::SoftQueues soft;
    std::set<int> idle;
    for (const auto* resources : {&formal_->contract().cpus,&formal_->contract().rps,&formal_->contract().npus})
        for (int resource : *resources)
            if (!formal_devices_.count(resource) && !formal_batches_.count(resource)) idle.insert(resource);
    for (const auto& job : active_jobs_) {
        if (job.second->state.load() != JobState::ACTIVE || !admitted_jobs_.count(job.first) || !formal_refs_.count(job.first)) continue;
        for (auto& entry : job.second->node_instances) {
            auto& node = entry.second;
            if (node.state.load() != NodeState::READY) continue;
            const auto ref = *formal_ref(node);
            if (formal_budgeted_.count(ref) && formal_batches_.count(node.execution_resource())) continue;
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
        if (!idle.count(resource)){formal_wait(*node,"HIGHER_PRIORITY_OR_INFLIGHT_RESOURCE_BUSY");continue;}
        formal_launch(node); idle.erase(resource);
    }
    formal_plan();
    for (const auto& job : active_jobs_) for (const auto& entry : job.second->node_instances)
        if (entry.second.state.load() == NodeState::DISPATCHED && entry.second.tmpl->node_type == NodeType::CPU)
            idle.erase(entry.second.execution_resource());
    for (auto& queue:soft)
        std::stable_sort(queue.second.begin(),queue.second.end(),[](const auto& first,const auto& second) {
            return std::tie(first.release,first.node) < std::tie(second.release,second.node);
        });
    auto admission_resident=formal_resident_;
    if(verify_reuse_)for(auto current=admission_resident.begin();current!=admission_resident.end();){
        const auto confirmed=confirmed_residency_.find(current->first);
        if(confirmed==confirmed_residency_.end()||confirmed->second.rm!=current->second)current=admission_resident.erase(current);
        else ++current;
    }
    const auto idle_before_selection=idle;
    const auto decision = formal_->select_cpu_fpga(soft,idle,admission_resident,
        std::none_of(formal_devices_.begin(),formal_devices_.end(),[](const auto& entry) { return entry.second.configuring; }),formal_weights_,true);
    for (const auto& action : decision.cpu) {
        auto* node = ready.at(action.instances.front());
        const auto& definition = formal_->contract().tasks.at(action.instances.front().task).nodes.at(action.instances.front().node);
        if (definition.resource>=0 && definition.resource!=action.resource) continue;
        const auto core = dispatcher_->cpu_core(action.resource);
        if (core<0 || !dispatcher_->supports_preemption(action.resource,node->tmpl->function_id)) continue;
        node->selected_resource_id=action.resource;
        node->selected_cpu_core=core;
        formal_launch(node);
    }
    if (decision.fpga) {
        formal_launch(ready.at(decision.fpga->instances.front()),decision.fpga);
    }
    formal_plan(); idle.clear();
    for (int resource : formal_->contract().npus) if (!formal_devices_.count(resource)) idle.insert(resource);
    const auto npu = formal_->select_npu(soft,idle,formal_weights_);
    if (npu) formal_launch(ready.at(npu->instances.front()),npu);
    for(const auto& queue:soft){
        const auto& demand=formal_->contract().tasks.at(queue.first.first).nodes.at(queue.first.second);
        if(demand.type==NodeType::CPU&&!queue.second.empty()){
            const auto ref=queue.second.front().node;auto* node=ready.at(ref);
            if(node->state.load()!=NodeState::READY||std::any_of(decision.cpu.begin(),decision.cpu.end(),[&](const auto& action){return action.instances.front()==ref;}))continue;
            if(!formal_->soft_cpu_enabled())formal_wait(*node,"SOFT_CPU_SAFETY_GATE");
            else {
                bool free=false,legal=false,qualified=false;
                for(int cpu:formal_->contract().cpus)if(idle_before_selection.count(cpu)){
                    free=true;if(demand.resource>=0&&demand.resource!=cpu)continue;legal=true;
                    if(dispatcher_->supports_preemption(cpu,node->tmpl->function_id))qualified=true;
                }
                formal_wait(*node,!free?"CPU_HIGHER_PRIORITY_OR_INFLIGHT_BUSY":!legal?"FIXED_CPU_MAPPING_NOT_AVAILABLE":!qualified?"CPU_SAFEPOINT_NOT_QUALIFIED":"UTILITY_SELECTION_WAIT");
            }
            continue;
        }
        if(demand.type==NodeType::FPGA&&!queue.second.empty()){
            const auto ref=queue.second.front().node;auto* node=ready.at(ref);
            if(node->state.load()!=NodeState::READY||(decision.fpga&&decision.fpga->instances.front()==ref))continue;
            if(!idle_before_selection.count(demand.resource))formal_wait(*node,"RP_OR_NONPREEMPTIVE_RESOURCE_BUSY");
            else if(!formal_->soft_enabled())formal_wait(*node,"SOFT_ACCELERATOR_SAFETY_GATE");
            else {
                const auto current=admission_resident.find(demand.resource);
                const auto config=current!=admission_resident.end()&&current->second==demand.rm?0:demand.reconfiguration;
                const auto assessed=formal_->assess({chapter4::ActionKind::Fpga,demand.resource,demand.execution+config,config});
                formal_wait(*node,assessed.accepted?"UTILITY_SELECTION_WAIT":assessed.reason);
            }
            continue;
        }
        if(demand.type!=NodeType::NPU||queue.second.empty())continue;
        const auto ref=queue.second.front().node;auto* node=ready.at(ref);
        if(node->state.load()!=NodeState::READY)continue;
        if(!idle.count(demand.resource))formal_wait(*node,"NPU_NONPREEMPTIVE_RESOURCE_BUSY");
        else if(!npu||!(npu->instances.front()==ref)){
            const auto assessment=formal_->assess({chapter4::ActionKind::Npu,demand.resource,demand.execution,0});
            formal_wait(*node,!formal_->soft_enabled()?"SOFT_ADMISSION_SUSPENDED_FOR_SAFETY":assessment.accepted?"UTILITY_SELECTION_WAIT":assessment.reason);
        }
    }
}

void RuntimeManager::formal_commit_action(const chapter4::SoftAction& action,const std::string& identity) {
    if (!formal_->commit(action.admission,identity)) {
        formal_->suspend_soft("accepted operation without a valid admission transaction");
        throw std::logic_error("formal admission transaction rejected after backend acceptance");
    }
    if (action.type!=NodeType::FPGA) return;
    DeviceBatch batch;
    batch.members={action.instances.begin(),action.instances.end()};
    batch.end=chapter4::checked_add(formal_tick(),action.admission.candidate.duration);
    batch.identity=next_batch_id_++;
    for (const auto& ref:action.instances) formal_budgeted_.insert(ref);
    formal_batches_[action.resource]=std::move(batch);
    record_trace({"BATCH_COMMIT",{},{},{},formal_batches_.at(action.resource).identity,action.resource,
                  start_time_us_+now_us(),0,0,-1,0,"members="+std::to_string(action.instances.size())+"; debit once, no refunds"});
}

void RuntimeManager::formal_continue_batches() {
    for (auto iterator=formal_batches_.begin();iterator!=formal_batches_.end();) {
        auto& batch=iterator->second;
        const auto resource=iterator->first;
        if (batch.failed) {
            for (const auto& ref:batch.members) {
                const auto owner=formal_owners_.at(ref);
                const auto job=active_jobs_.find(owner.first);
                if (job!=active_jobs_.end() && job->second->state.load()==JobState::ACTIVE) {
                    auto& node=job->second->node_instances.at(owner.second);
                    if (node.state.load()==NodeState::READY) fail_job_submission(&node,SubmitStatus::RP_ERROR);
                }
                formal_budgeted_.erase(ref);
            }
            record_trace({"BATCH_ABORT",{},{},{},batch.identity,resource,start_time_us_+now_us(),0,0,-1,0,"committed debits retained"});
            iterator=formal_batches_.erase(iterator); continue;
        }
        while (!batch.members.empty()) {
            const auto ref=batch.members.front();
            const auto owner=formal_owners_.at(ref);
            const auto job=active_jobs_.find(owner.first);
            if (job!=active_jobs_.end() && job->second->state.load()==JobState::ACTIVE) break;
            if (formal_devices_.count(resource)) break;
            formal_budgeted_.erase(ref); batch.members.pop_front();
        }
        if (batch.members.empty()) {
            record_trace({"BATCH_COMPLETE",{},{},{},batch.identity,resource,start_time_us_+now_us()});
            iterator=formal_batches_.erase(iterator);continue;
        }
        if (!formal_devices_.count(resource)) {
            const auto owner=formal_owners_.at(batch.members.front());
            const auto job=active_jobs_.find(owner.first);
            if (job!=active_jobs_.end() && job->second->state.load()==JobState::ACTIVE) {
                auto& node=job->second->node_instances.at(owner.second);
                if (node.state.load()==NodeState::READY) formal_launch(&node);
            }
        }
        ++iterator;
    }
}
