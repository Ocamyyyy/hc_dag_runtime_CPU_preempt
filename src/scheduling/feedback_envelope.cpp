#include "scheduling/formal_scheduler.h"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace chapter4 {
void FormalScheduler::settle_phase(Ref node,bool configuration,Tick measured,Tick budget){
    if(!feedback_)return;
    if(!contract_.tasks.at(node.task).hard)return;
    const auto& demand=contract_.tasks.at(node.task).nodes.at(node.node);
    if(measured<0||budget!=(configuration?demand.reconfiguration:demand.execution))throw std::invalid_argument("phase demand mismatch");
    if(settled_phases_.count({node,configuration}))return;
    record_overrun(node,measured,budget,configuration);
    settled_phases_.insert({node,configuration});unsettled_overruns_.erase({node,configuration});
    record_trace({"PHASE_SETTLED",now_,{-1,0,-1},node,0,0,0,configuration?"configuration completed; execution remains independently bounded":"execution completed"});
    ++revision_;reassess_feedback();
}
bool FormalScheduler::soft_cpu_enabled() const{
    if(!overrun_)return true;
    if(!feedback_)return false;
    for(const auto& reason:safety_reasons_)if(reason!="Soft accelerator exceeded admitted occupancy; remaining nonpreemptive bound unknown"&&reason!="Device API start delayed; shared wait remains unbounded")return false;
    for(const auto& phase:unsettled_overruns_)if(!phase.second&&contract_.tasks.at(phase.first.task).nodes.at(phase.first.node).type==NodeType::CPU)return false;
    return feedback_headroom(0).has_value();
}
void FormalScheduler::clear_device_start_wait(){
    if(feedback_&&safety_reasons_.erase("Device API start delayed; shared wait remains unbounded")){++revision_;reassess_feedback();}
}
void FormalScheduler::set_release_limits(std::map<int,unsigned> limits) {
    if(revision_)throw std::logic_error("release limits must precede scheduling");
    release_limits_=std::move(limits);
}
bool FormalScheduler::release_allowed(int identity,Tick release)const{
    const auto& task=contract_.tasks.at(identity);
    const auto limit=release_limits_.find(identity);
    return release>=task.offset && (release-task.offset)%task.period==0 &&
        (limit==release_limits_.end() || (release-task.offset)/task.period<limit->second);
}
void FormalScheduler::advance_clock(Tick now){
    if(now<now_)throw std::invalid_argument("nonmonotonic scheduler clock");
    if(now!=now_){now_=now;++revision_;}
}
void FormalScheduler::reassess_feedback(){
    if(!feedback_ || !overrun_ || !safety_reasons_.empty() || !unsettled_overruns_.empty())return;
    if(!feedback_headroom(0))return;
    for(const auto& entry:current_)if(entry.second<0)return;
    overrun_=false;++revision_;
    record_trace({"SOFT_ADMISSION_RESTORED",now_,{-1,0,-1},{},0,0,0,"settled demands, residual deadlines and retained path commitments checked"});
}
void FormalScheduler::clear_prediction_failure(){
    if(feedback_ && safety_reasons_.erase("Hard prediction infeasible; remaining upper demand not certified")){
        ++revision_;reassess_feedback();
    }
}
void FormalScheduler::clear_settled_soft_overrun(){
    if(feedback_ && safety_reasons_.erase("Soft accelerator exceeded admitted occupancy; remaining nonpreemptive bound unknown")){
        ++revision_;reassess_feedback();
    }
}
void FormalScheduler::enable_actual_feedback() {
    if (revision_ || !committed_.empty()) throw std::logic_error("select feedback before scheduling");
    feedback_ = true;
}

void FormalScheduler::set_soft_occupancies(std::vector<FixedOccupancy> occupancies) {
    for (const auto& occupancy : occupancies)
        if (occupancy.hard_node || occupancy.end < 0) throw std::invalid_argument("invalid committed Soft occupancy");
    soft_occupancies_ = std::move(occupancies);
    ++revision_;
}

std::optional<Tick> FormalScheduler::feedback_headroom(Tick added) const {
    Tick blocking = added;
    Tick horizon = checked_add(now_,added);
    for (const auto& occupancy : soft_occupancies_) {
        blocking = checked_add(blocking,std::max<Tick>(0,occupancy.end-now_));
        horizon = std::max(horizon,occupancy.end);
    }
    const auto residual = [&](const Task& task,const JobSnapshot* job) {
        Tick work = 0;
        for (const auto& entry : task.nodes) {
            if (job && job->completed.count(entry.first)) continue;
            Tick execution = entry.second.execution;
            if (job && entry.second.type == NodeType::CPU && job->cpu_service.count(entry.first))
                execution -= std::min(execution,job->cpu_service.at(entry.first));
            const bool configured=job&&settled_phases_.count({Ref{task.id,job->id,entry.first},true});
            work = checked_add(work,checked_add(execution,contract_.frozen_wait_window_feedback&&configured?0:entry.second.reconfiguration));
        }
        return work;
    };
    std::map<std::pair<int,Tick>,const JobSnapshot*> jobs;
    for (const auto& entry : schedule_)
        jobs[{entry.second.task,entry.second.release}] = &entry.second;
    const auto future = [&](const Task& task,Tick end,auto visitor) {
        const auto retired_task=retired_release_.find(task.id);
        Tick index=retired_task==retired_release_.end()?0:(retired_task->second-task.offset)/task.period+1;
        unsigned count = 0;
        for (;; ++index) {
            if (++count > 100000 || index > (INT64_MAX-task.offset)/task.period)
                throw std::runtime_error("feedback release horizon exceeded");
            const Tick release = checked_add(task.offset,index*task.period);
            if(!release_allowed(task.id,release))break;
            if (release > end) break;
            const auto retired = retired_release_.find(task.id);
            if (jobs.count({task.id,release}) ||
                (retired != retired_release_.end() && release <= retired->second)) continue;
            visitor(release);
        }
    };
    std::vector<std::pair<const Task*,Tick>> targets;
    for (const auto& entry : jobs) {
        const auto& task = contract_.tasks.at(entry.first.first);
        if (entry.second->completed.size() != task.nodes.size()) targets.push_back({&task,entry.first.second});
    }
    for (const auto& entry : contract_.tasks) if (entry.second.hard)
        future(entry.second,horizon,[&](Tick release) { targets.push_back({&entry.second,release}); });
    Tick margin = std::numeric_limits<Tick>::max();
    for (const auto& target : targets) {
        const Tick deadline = checked_add(target.second,*target.first->deadline);
        Tick work = blocking;
        for (const auto& entry : jobs) work = checked_add(work,residual(contract_.tasks.at(entry.first.first),entry.second));
        for (const auto& entry : contract_.tasks) if (entry.second.hard)
            future(entry.second,deadline-1,[&](Tick) { work = checked_add(work,residual(entry.second,nullptr)); });
        Tick priority_work=blocking;
        for(const auto& entry:jobs)if(entry.first.first<=target.first->id)
            priority_work=checked_add(priority_work,residual(contract_.tasks.at(entry.first.first),entry.second));
        for(const auto& entry:contract_.tasks)if(entry.second.hard && entry.first<=target.first->id)
            future(entry.second,deadline-1,[&](Tick){priority_work=checked_add(priority_work,residual(entry.second,nullptr));});
        const auto current=jobs.find({target.first->id,target.second});
        for(const auto& entry:target.first->nodes){
            if(current!=jobs.end() && current->second->completed.count(entry.first))continue;
            if(contract_.frozen_wait_window_feedback&&entry.second.type==NodeType::CPU)continue;
            Tick lower_block=0,rec_block=0;
            for(const auto& lower:contract_.tasks)if(!lower.second.hard || lower.first>target.first->id)
                for(const auto& possible:lower.second.nodes){
                    const auto& other=possible.second;
                    const bool device=entry.second.type!=NodeType::CPU && other.type!=NodeType::CPU;
                    if(entry.second.resource==other.resource || (device && contract_.serial_device_domain) ||
                       (entry.second.type==NodeType::CPU && other.type==NodeType::CPU && other.resource<0))
                        lower_block=std::max(lower_block,checked_add(other.execution,other.reconfiguration));
                    if(entry.second.type==NodeType::FPGA && other.type==NodeType::FPGA && entry.second.resource!=other.resource)
                        rec_block=std::max(rec_block,other.reconfiguration);
                }
            priority_work=checked_add(priority_work,checked_add(lower_block,rec_block));
        }
        work=contract_.frozen_wait_window_feedback?priority_work:std::min(work,priority_work);
        const Tick available = deadline-std::max(now_,target.second);
        if (available < work) return {};
        margin = std::min(margin,available-work);
    }
    return margin;
}

Admission FormalScheduler::assess_feedback(Candidate candidate) const {
    Admission result;
    result.revision = revision_;
    result.candidate = candidate;
    if (!feedback_headroom(candidate.duration)) { result.reason = "RESIDUAL_WORK_ENVELOPE_EXHAUSTED"; return result; }
    const Tick end = checked_add(now_,candidate.duration);
    for (const auto& entry : contract_.tasks) {
        const auto& task = entry.second;
        if (!task.hard) continue;
        std::map<Tick,const JobSnapshot*> releases;
        for (const auto& job : schedule_) if (job.second.task == task.id) releases[job.second.release] = &job.second;
        const auto retired_task=retired_release_.find(task.id);
        Tick index=retired_task==retired_release_.end()?0:(retired_task->second-task.offset)/task.period+1;
        for (unsigned count=0;;++count,++index) {
            if (count >= 100000 || index > (INT64_MAX-task.offset)/task.period) throw std::runtime_error("feedback admission horizon exceeded");
            const Tick release = checked_add(task.offset,index*task.period);
            if(!release_allowed(task.id,release))break;
            if (release > end) break;
            const auto retired = retired_release_.find(task.id);
            if (!releases.count(release) &&
                (retired == retired_release_.end() || release > retired->second)) releases[release] = nullptr;
        }
        for (const auto& release : releases) for (const auto& path : task.paths) {
            if (release.second && std::all_of(path.second.begin(),path.second.end(),[&](int node) { return release.second->completed.count(node); })) continue;
            const PathKey key{task.id,release.first,path.first};
            if (candidate.duration > remaining(key)+1e-9) {
                result.reason = "PATH_SLACK_EXHAUSTED";
                result.debits.clear();
                return result;
            }
            result.debits.push_back({key,candidate.duration,!release.second});
        }
    }
    result.accepted = true;
    return result;
}
}
