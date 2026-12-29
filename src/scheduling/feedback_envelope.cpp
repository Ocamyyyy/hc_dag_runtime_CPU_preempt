#include "scheduling/formal_scheduler.h"
#include <algorithm>
#include <limits>
#include <stdexcept>

namespace chapter4 {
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
            work = checked_add(work,checked_add(execution,entry.second.reconfiguration));
        }
        return work;
    };
    std::map<std::pair<int,Tick>,const JobSnapshot*> jobs;
    for (const auto& entry : schedule_)
        jobs[{entry.second.task,entry.second.release}] = &entry.second;
    const auto future = [&](const Task& task,Tick end,auto visitor) {
        Tick index = now_ <= task.offset ? 0 : (now_-task.offset)/task.period;
        unsigned count = 0;
        for (;; ++index) {
            if (++count > 100000 || index > (INT64_MAX-task.offset)/task.period)
                throw std::runtime_error("feedback release horizon exceeded");
            const Tick release = checked_add(task.offset,index*task.period);
            if (release > end) break;
            const auto retired = retired_release_.find(task.id);
            if (release < now_ || jobs.count({task.id,release}) ||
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
        Tick index = now_ <= task.offset ? 0 : (now_-task.offset)/task.period;
        for (unsigned count=0;;++count,++index) {
            if (count >= 100000 || index > (INT64_MAX-task.offset)/task.period) throw std::runtime_error("feedback admission horizon exceeded");
            const Tick release = checked_add(task.offset,index*task.period);
            if (release > end) break;
            const auto retired = retired_release_.find(task.id);
            if (release >= now_ && !releases.count(release) &&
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
