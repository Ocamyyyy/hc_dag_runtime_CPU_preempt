#include "scheduling/formal_scheduler.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <queue>
#include <stdexcept>

namespace chapter4 {
namespace {
enum class EventKind { Arrival, Finish, RecAvailable, Unblock };
struct Event {
    Tick time;
    uint64_t sequence;
    EventKind kind;
    Ref node;
    int resource;
    bool operator>(const Event& other) const {
        return std::tie(time, sequence) > std::tie(other.time, other.sequence);
    }
};
struct Running {
    Ref node;
    Tick start;
    Tick remaining;
    uint64_t sequence;
};
bool same(const Debit& left, const Debit& right) {
    return left.key == right.key && left.cost == right.cost && left.future == right.future;
}
}

Schedule predict_hard(const Contract& contract, const Schedule& jobs, Tick now,
                      const std::vector<FixedOccupancy>& fixed) {
    if (now < 0) throw std::invalid_argument("negative planning time");
    Schedule result = jobs;
    std::priority_queue<Event, std::vector<Event>, std::greater<Event>> events;
    std::map<int, std::map<Ref, Tick>> queues;
    std::map<int, Running> running;
    std::set<uint64_t> cancelled;
    std::map<Ref, unsigned> predecessors;
    std::optional<Ref> rec_owner;
    uint64_t sequence = 0;
    const auto push = [&](Tick time, EventKind kind, Ref node, int resource) {
        const auto assigned = sequence++;
        events.push({time, assigned, kind, node, resource});
        return assigned;
    };
    for (const auto& entry : result) {
        auto& job = result.at(entry.first);
        const auto& task = contract.tasks.at(job.task);
        if (!task.hard || entry.first != JobKey{job.task, job.id} || job.release < 0 || job.id < 1)
            throw std::invalid_argument("invalid predictive Hard Job");
        for (auto iterator = job.predictions.begin(); iterator != job.predictions.end();) {
            if (!job.completed.count(iterator->first)) iterator = job.predictions.erase(iterator);
            else ++iterator;
        }
        for (int node_id : job.completed) if (!task.nodes.count(node_id))
            throw std::invalid_argument("unknown completed node");
        for (const auto& history : job.executed_cpu_intervals) {
            if (task.nodes.at(history.first).type != NodeType::CPU) throw std::invalid_argument("non-CPU service history");
            Tick service = 0;
            Tick previous_end = job.release;
            for (const auto& interval : history.second) {
                if (interval.start < previous_end || interval.end < interval.start || interval.end > now)
                    throw std::invalid_argument("invalid executed CPU interval");
                service = checked_add(service,interval.end-interval.start);
                previous_end = interval.end;
            }
            if (!job.cpu_service.count(history.first) || service != job.cpu_service.at(history.first))
                throw std::invalid_argument("CPU history/service mismatch");
            job.predictions[history.first].cpu = history.second;
        }
        for (const auto& node_entry : task.nodes) {
            const auto& node = node_entry.second;
            const auto service = job.cpu_service.count(node.id) ? job.cpu_service.at(node.id) : 0;
            if (service < 0 || service > node.execution || (service && node.type != NodeType::CPU))
                throw std::invalid_argument("invalid measured CPU service");
            unsigned count = 0;
            for (int predecessor : node.predecessors) if (!job.completed.count(predecessor)) ++count;
            predecessors[{job.task, job.id, node.id}] = count;
            if (job.completed.count(node.id) && count) throw std::invalid_argument("completed node before predecessor");
        }
        push(std::max(now, job.release), EventKind::Arrival, {job.task, job.id, -1}, -1);
    }
    for (const auto& hold : fixed) {
        bool resource_known = false;
        const bool rp_resource = std::find(contract.rps.begin(),contract.rps.end(),hold.resource) != contract.rps.end();
        for (const auto* group : {&contract.cpus,&contract.rps,&contract.npus})
            resource_known |= std::find(group->begin(),group->end(),hold.resource) != group->end();
        if (hold.end <= now || hold.rec_end < 0 || hold.rec_end > hold.end ||
            !resource_known || hold.resource == contract.rec || running.count(hold.resource) ||
            (hold.rec_end > now && !rp_resource))
            throw std::invalid_argument("invalid/overlapping fixed occupancy");
        const Ref owner = hold.hard_node.value_or(Ref{-1, static_cast<int64_t>(sequence), hold.resource});
        if (hold.hard_node) {
            auto& job = result.at({owner.task, owner.job});
            const auto& node = contract.tasks.at(owner.task).nodes.at(owner.node);
            if (node.type == NodeType::CPU || node.resource != hold.resource || job.completed.count(owner.node))
                throw std::invalid_argument("fixed Hard occupancy must be in-flight RP/NPU");
            const auto previous = jobs.at({owner.task, owner.job}).predictions.find(owner.node);
            if (previous == jobs.at({owner.task, owner.job}).predictions.end() || !previous->second.device)
                throw std::invalid_argument("fixed occupancy requires original start boundary");
            job.predictions[owner.node] = previous->second;
            job.predictions[owner.node].device->end = hold.end;
            if (hold.rec_end > 0) job.predictions[owner.node].config_end = hold.rec_end;
        }
        const auto finish = push(hold.end, hold.hard_node ? EventKind::Finish : EventKind::Unblock, owner, hold.resource);
        running[hold.resource] = {owner, now, hold.end - now, finish};
        if (hold.rec_end > now) {
            if (rec_owner) throw std::invalid_argument("conflicting fixed Rec owners");
            rec_owner = owner;
            push(hold.rec_end, EventKind::RecAvailable, owner, hold.resource);
        }
    }
    size_t boundaries = 0;
    while (!events.empty()) {
        if (++boundaries > 1000000) throw std::runtime_error("Hard prediction boundary budget exhausted");
        const Tick time = events.top().time;
        std::vector<Event> group;
        while (!events.empty() && events.top().time == time) {
            const auto event = events.top(); events.pop();
            if (!cancelled.erase(event.sequence)) group.push_back(event);
        }
        if (group.empty()) continue;
        for (const auto& event : group) {
            if (event.kind == EventKind::RecAvailable) {
                if (rec_owner && *rec_owner == event.node) rec_owner.reset();
            } else if (event.kind == EventKind::Unblock) {
                if (running.at(event.resource).node == event.node) running.erase(event.resource);
            } else if (event.kind == EventKind::Arrival) {
                const auto& task = contract.tasks.at(event.node.task);
                const auto& job = result.at({event.node.task, event.node.job});
                for (const auto& entry : task.nodes) {
                    const auto& node = entry.second;
                    Ref ref{task.id, job.id, node.id};
                    const auto active = running.find(node.resource);
                    if (job.completed.count(node.id) || predecessors.at(ref) ||
                        (active != running.end() && active->second.node == ref)) continue;
                    queues[node.resource][ref] = node.execution - (job.cpu_service.count(node.id) ? job.cpu_service.at(node.id) : 0);
                }
            } else {
                const auto active = running.find(event.resource);
                if (active == running.end() || !(active->second.node == event.node))
                    throw std::logic_error("stale predictive completion");
                running.erase(active);
                if (rec_owner && *rec_owner == event.node) rec_owner.reset();
                const auto& task = contract.tasks.at(event.node.task);
                for (const auto& entry : task.nodes) {
                    const auto& node = entry.second;
                    if (std::find(node.predecessors.begin(), node.predecessors.end(), event.node.node) == node.predecessors.end()) continue;
                    Ref next{event.node.task, event.node.job, node.id};
                    if (--predecessors.at(next) == 0) queues[node.resource][next] = node.execution;
                }
            }
        }
        for (int resource : contract.cpus) {
            auto& ready = queues[resource];
            if (ready.empty()) continue;
            const auto best = ready.begin();
            auto active = running.find(resource);
            if (active != running.end()) {
                if (active->second.node.task < 0 || !(best->first < active->second.node)) continue;
                const auto old = active->second;
                const Tick residual = old.remaining - (time - old.start);
                if (residual < 0) throw std::logic_error("negative preemption residual");
                cancelled.insert(old.sequence);
                result.at({old.node.task, old.node.job}).predictions.at(old.node.node).cpu.back().end = time;
                if (residual) ready[old.node] = residual;
                running.erase(active);
            }
            const auto selected = *ready.begin(); ready.erase(ready.begin());
            const Tick end = checked_add(time, selected.second);
            result.at({selected.first.task, selected.first.job}).predictions[selected.first.node].cpu.push_back({time, end});
            const auto finish = push(end, EventKind::Finish, selected.first, resource);
            running[resource] = {selected.first, time, selected.second, finish};
        }
        for (int resource : contract.npus) {
            auto& ready = queues[resource];
            if(contract.serial_device_domain){
                bool busy=false;for(const auto& active:running)if(std::find(contract.cpus.begin(),contract.cpus.end(),active.first)==contract.cpus.end())busy=true;
                for(int partition:contract.rps)if(!queues[partition].empty() && !ready.empty() && queues[partition].begin()->first<ready.begin()->first)busy=true;
                if(busy)continue;
            }
            if (running.count(resource) || ready.empty()) continue;
            const auto selected = *ready.begin(); ready.erase(ready.begin());
            const Tick end = checked_add(time, contract.tasks.at(selected.first.task).nodes.at(selected.first.node).execution);
            auto& prediction = result.at({selected.first.task, selected.first.job}).predictions[selected.first.node];
            prediction.device = Interval{time, end}; prediction.config_end = time;
            const auto finish = push(end, EventKind::Finish, selected.first, resource);
            running[resource] = {selected.first, time, end - time, finish};
        }
        if (!rec_owner) {
            std::optional<std::pair<Ref, int>> selected;
            for (int resource : contract.rps) {
                const auto& ready = queues[resource];
                if (!running.count(resource) && !ready.empty() && (!selected || ready.begin()->first < selected->first))
                    selected = {ready.begin()->first, resource};
            }
            bool domain_busy=false;
            if(contract.serial_device_domain)for(const auto& active:running)
                if(std::find(contract.cpus.begin(),contract.cpus.end(),active.first)==contract.cpus.end())domain_busy=true;
            if (selected && !domain_busy) {
                const auto ref = selected->first;
                const int resource = selected->second;
                queues[resource].erase(ref);
                const auto& node = contract.tasks.at(ref.task).nodes.at(ref.node);
                const Tick config_end = checked_add(time, node.reconfiguration);
                const Tick end = checked_add(config_end, node.execution);
                auto& prediction = result.at({ref.task, ref.job}).predictions[ref.node];
                prediction.device = Interval{time, end}; prediction.config_end = config_end;
                rec_owner = ref;
                push(config_end, EventKind::RecAvailable, ref, resource);
                const auto finish = push(end, EventKind::Finish, ref, resource);
                running[resource] = {ref, time, end - time, finish};
            }
        }
    }
    for (const auto& entry : result) {
        const auto& job = entry.second;
        const auto& task = contract.tasks.at(job.task);
        for (const auto& node : task.nodes) {
            if (job.completed.count(node.first)) continue;
            const auto found = job.predictions.find(node.first);
            if (found == job.predictions.end()) throw std::logic_error("incomplete Hard prediction");
            const auto& prediction = found->second;
            const Tick end = prediction.device ? prediction.device->end : prediction.cpu.back().end;
            if (end > checked_add(job.release, *task.deadline))
                throw std::runtime_error("Unified admission prediction exceeded Hard deadline");
        }
    }
    return result;
}

std::map<int, Interval> waiting_windows(const Task& task, const JobSnapshot* job, Tick release, Tick now) {
    std::map<int, Tick> finish;
    std::map<int, Interval> result;
    for (int node_id : task.order) {
        const auto& node = task.nodes.at(node_id);
        if (job && job->completed.count(node_id)) { finish[node_id] = now; continue; }
        const Prediction* prediction = nullptr;
        if (job) {
            const auto found = job->predictions.find(node_id);
            if (found != job->predictions.end()) prediction = &found->second;
        }
        if (prediction && prediction->device && prediction->device->start <= now && now < prediction->device->end) {
            finish[node_id] = prediction->device->end;
            continue;
        }
        if (prediction && node.type == NodeType::CPU && !prediction->cpu.empty() && prediction->cpu.front().start < now) {
            Tick remaining = 0;
            for (const auto& interval : prediction->cpu)
                remaining = checked_add(remaining, std::max<Tick>(0, interval.end - std::max(now, interval.start)));
            finish[node_id] = checked_add(now, node.minimum_execution ? 0 : remaining);
            continue;
        }
        Tick earliest = std::max(now, release);
        for (int predecessor : node.predecessors) earliest = std::max(earliest, finish.at(predecessor));
        if (release > now) earliest = checked_add(release, task.est.at(node_id));
        const Tick latest = release + task.lst.at(node_id);
        if (earliest <= latest) result[node_id] = {earliest, checked_add(latest, 1)};
        finish[node_id] = checked_add(earliest, node.minimum_occupancy());
    }
    return result;
}

Tick union_length(std::vector<Interval> intervals) {
    std::sort(intervals.begin(), intervals.end(), [](const auto& left, const auto& right) {
        return std::tie(left.start, left.end) < std::tie(right.start, right.end);
    });
    Tick total = 0;
    std::optional<Tick> end;
    for (const auto& interval : intervals) {
        if (interval.start >= interval.end) continue;
        const Tick begin = end ? std::max(interval.start, *end) : interval.start;
        total = checked_add(total, std::max<Tick>(0, interval.end - begin));
        end = end ? std::max(*end, interval.end) : interval.end;
    }
    return total;
}

FormalScheduler::FormalScheduler(Contract contract, Mode mode)
    : contract_(std::move(contract)), mode_(mode) {}

void FormalScheduler::suspend_soft(const std::string& reason) {
    overrun_ = true;
    if (safety_reasons_.count(reason) || safety_reasons_.size() >= 64) return;
    safety_reasons_.insert(reason);
    ++revision_;
    record_trace({"RUNTIME_SAFETY_GATE",now_,{-1,0,-1},{},0,0,0,reason});
}

void FormalScheduler::materialize(int task_id, Tick release) {
    const auto& task = contract_.tasks.at(task_id);
    for (const auto& path : task.initial_slack) {
        PathKey key{task_id, release, path.first};
        if (current_.count(key)) continue;
        const auto inherited = future_.count(key) ? future_.at(key) : 0;
        current_[key] = path.second - inherited;
        record_trace({"PATH_MATERIALIZE",now_,key,{},inherited,0,0,
                      inherited ? "future reservation inherited" : "initial path budget",
                      current_.at(key),path.second});
        future_.erase(key);
    }
    ++revision_;
}

void FormalScheduler::update(Schedule schedule, Tick now) {
    if (now < now_) throw std::invalid_argument("logical clock must be monotonic");
    for (const auto& previous : schedule_) {
        const auto next = schedule.find(previous.first);
        const auto& task = contract_.tasks.at(previous.second.task);
        if (next == schedule.end()) {
            if (previous.second.completed.size() != task.nodes.size())
                throw std::invalid_argument("replan cannot discard unfinished Hard Job");
            continue;
        }
        if (next->second.release != previous.second.release ||
            !std::includes(next->second.completed.begin(),next->second.completed.end(),
                           previous.second.completed.begin(),previous.second.completed.end()))
            throw std::invalid_argument("replan changed Job identity or completed work");
        for (const auto& service : previous.second.cpu_service) {
            const auto updated = next->second.cpu_service.find(service.first);
            if (updated == next->second.cpu_service.end() || updated->second < service.second)
                throw std::invalid_argument("replan lost received CPU service");
        }
    }
    std::set<std::pair<int, Tick>> releases;
    for (const auto& entry : schedule) {
        const auto& job = entry.second;
        const auto& task = contract_.tasks.at(job.task);
        if (!task.hard || entry.first != JobKey{job.task, job.id} || job.release < 0 ||
            !releases.insert({job.task, job.release}).second)
            throw std::invalid_argument("invalid/duplicate Hard release");
    }
    schedule_ = std::move(schedule);
    now_ = now;
    record_trace({"PREDICTION_UPDATE",now_,{-1,0,-1},{},0,0,0,"actual runtime snapshot; committed debits retained"});
    for (const auto& entry : schedule_) materialize(entry.second.task, entry.second.release);
    ++revision_;
    reassess_feedback();
}

double FormalScheduler::remaining(PathKey key) const {
    if (current_.count(key)) return current_.at(key);
    const double initial = contract_.tasks.at(std::get<0>(key)).initial_slack.at(std::get<2>(key));
    return initial - (future_.count(key) ? future_.at(key) : 0);
}

Admission FormalScheduler::assess(Candidate candidate) const {
    ++admission_calls_;
    Admission result;
    result.revision = revision_;
    result.candidate = candidate;
    if (committed_.size() >= 65536) { result.reason = "ACTION_ID_CAPACITY: admission suspended without forgetting commitments"; return result; }
    if (overrun_) { result.reason = "TIMING_CONTRACT_VIOLATION: Soft admission suspended"; return result; }
    const auto& legal = candidate.kind == ActionKind::Fpga ? contract_.rps : contract_.npus;
    if (candidate.duration <= 0 || candidate.rec < 0 || candidate.rec > candidate.duration ||
        (candidate.kind == ActionKind::Npu && candidate.rec) ||
        std::find(legal.begin(), legal.end(), candidate.resource) == legal.end()) {
        result.reason = "INVALID_ACTION"; return result;
    }
    const Tick end = checked_add(now_, candidate.duration);
    if (feedback_&&!contract_.frozen_wait_window_feedback) return assess_feedback(candidate);
    if(feedback_&&contract_.frozen_wait_window_feedback&&!feedback_headroom(candidate.duration)){
        result.reason="RESIDUAL_PRIORITY_WORK_ENVELOPE";return result;
    }
    struct View { const Task* task; Tick release; const JobSnapshot* job; std::map<int, Interval> windows; };
    std::vector<View> views;
    for (const auto& task_entry : contract_.tasks) {
        const auto& task = task_entry.second;
        if (!task.hard) continue;
        std::map<Tick, const JobSnapshot*> releases;
        for (const auto& entry : schedule_) if (entry.second.task == task.id) releases[entry.second.release] = &entry.second;
        const Tick first = now_ <= task.offset ? 0 : (now_ - task.offset) / task.period;
        for (Tick index = first;; ++index) {
            if (index > INT64_MAX / task.period) break;
            const Tick release = checked_add(task.offset, index * task.period);
            if(!release_allowed(task.id,release))break;
            if (release > end) break;
            const auto retired = retired_release_.find(task.id);
            if (release >= now_ && !releases.count(release) &&
                (retired == retired_release_.end() || release > retired->second)) releases[release] = nullptr;
            if (releases.size() > 100000) throw std::runtime_error("admission release horizon exceeded");
        }
        for (const auto& entry : releases) {
            if (!entry.second && entry.first < now_) continue;
            views.push_back({&task, entry.first, entry.second, waiting_windows(task, entry.second, entry.first, now_)});
        }
    }
    for (const auto& view : views) for (const auto& path : view.task->paths) {
        std::vector<Interval> intervals;
        bool target_at_end = false;
        for (int node_id : path.second) {
            const auto& node = view.task->nodes.at(node_id);
            const auto found = view.windows.find(node_id);
            if (found == view.windows.end()) continue;
            const auto window = found->second;
            Tick stop;
            if (candidate.kind == ActionKind::Npu) {
                if (node.type != NodeType::NPU || node.resource != candidate.resource) continue;
                stop = end;
            } else {
                if (node.type != NodeType::FPGA) continue;
                stop = node.resource == candidate.resource ? end : checked_add(now_, candidate.rec);
                target_at_end |= node.resource == candidate.resource && window.start <= end && end < window.end;
            }
            intervals.push_back({std::max(now_, window.start), std::min(stop, window.end)});
        }
        Tick cost = union_length(std::move(intervals));
        if (candidate.kind == ActionKind::Fpga && target_at_end) {
            Tick extra = 0;
            for (const auto& other : views) {
                if (other.task->id <= view.task->id) continue;
                for (const auto& entry : other.task->nodes) {
                    const auto& node = entry.second;
                    if (node.type != NodeType::FPGA || node.resource == candidate.resource) continue;
                    if (checked_add(other.release, other.task->est.at(node.id)) <= end &&
                        end <= other.release + other.task->lst.at(node.id) + node.reconfiguration)
                        extra = std::max(extra, node.reconfiguration);
                }
            }
            cost = checked_add(cost, extra);
        }
        if (!cost) continue;
        PathKey key{view.task->id, view.release, path.first};
        if (cost > remaining(key) + 1e-9) {
            result.reason = "PATH_SLACK_EXHAUSTED"; result.debits.clear(); return result;
        }
        result.debits.push_back({key, cost, !view.job});
    }
    result.accepted = true;
    return result;
}

bool FormalScheduler::commit(const Admission& admission, const std::string& action_id) {
    if (!admission.accepted || admission.revision != revision_ || action_id.empty() || committed_.count(action_id)) return false;
    const auto fresh = assess(admission.candidate);
    if (!fresh.accepted || fresh.debits.size() != admission.debits.size() ||
        !std::equal(fresh.debits.begin(), fresh.debits.end(), admission.debits.begin(), same)) return false;
    committed_.insert(action_id);
    for (const auto& debit : fresh.debits) {
        Tick used_credit=0;
        if (debit.future) future_[debit.key] += debit.cost;
        else {
            const auto initial = remaining(debit.key);
            const auto uncredited=std::max<Tick>(0,static_cast<Tick>(std::floor(initial-credited_[debit.key])));
            used_credit=std::min(credited_[debit.key],std::max<Tick>(0,debit.cost-uncredited));
            credited_[debit.key]-=used_credit;
            current_[debit.key] = initial - debit.cost;
        }
        Trace record{"PATH_DEBIT", now_, debit.key, {}, double(debit.cost), 0, 0,
                          action_id + (debit.future ? ":future" : ":current"),remaining(debit.key),
                          contract_.tasks.at(std::get<0>(debit.key)).initial_slack.at(std::get<2>(debit.key))};
        record.used=used_credit;record_trace(std::move(record));
    }
    ++revision_;
    return true;
}

void FormalScheduler::record_saving(const Saving& saving) {
    if (saving.actual_execution < 0 || saving.actual_configuration < 0 ||
        saving.conservative_execution < 0 || saving.conservative_configuration < 0)
        throw std::invalid_argument("negative measured demand");
    if (!saving.completed_successfully || savings_.count(saving.node)) return;
    const auto& task = contract_.tasks.at(saving.node.task);
    const auto& node = task.nodes.at(saving.node.node);
    const auto job = schedule_.find({saving.node.task, saving.node.job});
    if (!task.hard || job == schedule_.end() || !job->second.completed.count(saving.node.node))
        throw std::invalid_argument("saving requires matching completed Hard node");
    if (saving.conservative_execution != node.execution || saving.conservative_configuration != node.reconfiguration)
        throw std::invalid_argument("saving differs from imported analysis demand");
    if (saving.same_execution_boundary && saving.actual_execution > node.execution)
        record_overrun(saving.node,saving.actual_execution,node.execution);
    if (saving.same_configuration_boundary && saving.actual_configuration > node.reconfiguration)
        record_overrun(saving.node,saving.actual_configuration,node.reconfiguration,true);
    unsettled_overruns_.erase({saving.node,false});unsettled_overruns_.erase({saving.node,true});
    settled_phases_.insert({saving.node,false});settled_phases_.insert({saving.node,true});
    savings_.insert(saving.node);
    const Tick execution = saving.same_execution_boundary ? std::max<Tick>(0, node.execution - saving.actual_execution) : 0;
    const Tick configuration = saving.same_configuration_boundary ? std::max<Tick>(0, node.reconfiguration - saving.actual_configuration) : 0;
    for (const auto& path : task.paths) if (std::find(path.second.begin(), path.second.end(), node.id) != path.second.end()) {
        const PathKey key{task.id,job->second.release,path.first};
        record_trace({"SAVING_CANDIDATE_ONLY", now_, key,
                          saving.node, 0, execution, configuration,
                          feedback_ ? "candidate checked against remaining-work envelope" :
                          mode_ == Mode::SlackReclaim ? "NO_CERTIFICATE: never credited to admission" : "shadow only"});
        if (feedback_ && safety_reasons_.empty() && !std::all_of(path.second.begin(),path.second.end(),[&](int identity) {
            return job->second.completed.count(identity);
        })) {
            const auto headroom = feedback_headroom(0);
            const Tick potential = checked_add(execution,configuration);
            const Tick capacity = headroom ? std::max<Tick>(0,*headroom-static_cast<Tick>(std::ceil(std::max(0.0,remaining(key))))) : 0;
            const Tick credit = std::min(potential,capacity);
            if (credit) {
                current_[key] = remaining(key)+credit;
                credited_[key] = checked_add(credited_[key],credit);
                certified_total_ = checked_add(certified_total_,credit);
                record_trace({"PATH_RECLAIM",now_,key,saving.node,0,execution,configuration,
                    "PRIORITY_RESOURCE_OR_SERIAL_ENVELOPE_V2; lower-priority per-node blocking bounded by full reservation; commitments retained",current_.at(key),task.initial_slack.at(path.first),credit});
                ++revision_;
            }
        }
    }
    if (!feedback_ && ((saving.same_execution_boundary && node.minimum_execution && saving.actual_execution < *node.minimum_execution) ||
        (saving.same_configuration_boundary && node.type == NodeType::FPGA && node.minimum_reconfiguration &&
         saving.actual_configuration < *node.minimum_reconfiguration))) {
        overrun_ = true;
        ++revision_;
        record_trace({"TIMING_LOWER_BOUND_VIOLATION", now_, {-1,0,-1}, saving.node, 0, 0, 0,
                          "actual demand below imported minimum; waiting-window certificate no longer applicable"});
    }
    reassess_feedback();
}

void FormalScheduler::record_overrun(Ref node,Tick measured,Tick budget){record_overrun(node,measured,budget,false);}

void FormalScheduler::record_overrun(Ref node, Tick measured, Tick budget, bool configuration) {
    if (measured <= budget) return;
    overrun_ = true;
    if(feedback_){
        const auto job=schedule_.find({node.task,node.job});
        if(job!=schedule_.end() && contract_.tasks.at(node.task).hard){
            const Tick excess=measured-budget;
            auto& accounted=overrun_debits_[{node,configuration}];
            if(excess<=accounted)return;
            const Tick additional=excess-accounted;accounted=excess;
            if(!job->second.completed.count(node.node)&&!settled_phases_.count({node,configuration}))unsettled_overruns_.insert({node,configuration});
            const auto& task=contract_.tasks.at(node.task);
            for(const auto& path:task.paths)if(std::find(path.second.begin(),path.second.end(),node.node)!=path.second.end()){
                const PathKey key{node.task,job->second.release,path.first};
                const auto before=remaining(key);current_[key]=before-additional;
                credited_[key]=std::min(credited_[key],static_cast<Tick>(std::floor(std::max(0.0,current_[key]))));
                record_trace({"PATH_OVERRUN_DEBIT",now_,key,node,double(additional),0,0,
                    std::string(configuration?"configuration":"execution")+" incremental excess; prior="+std::to_string(before),current_[key],task.initial_slack.at(path.first)});
            }
        }
    }else if (!overrun_nodes_.insert(node).second) return;
    ++revision_;
    record_trace({"BUDGET_OVERRUN", now_, {-1, 0, -1}, node, 0, 0, 0,
                      std::to_string(measured) + ">" + std::to_string(budget)});
}

void FormalScheduler::retire_settled_job(JobKey identity, bool aborted) {
    const auto found = schedule_.find(identity);
    if (found == schedule_.end()) return;
    const auto& job = found->second;
    if (job.completed.size() != contract_.tasks.at(job.task).nodes.size() && !(aborted && overrun_))
        throw std::logic_error("cannot retire unfinished Hard job without failure isolation");
    record_trace({"HARD_JOB_RETIRED",now_,{job.task,job.release,-1},{job.task,job.id,-1},0,0,0,
                  aborted ? "settled failure; Soft remains suspended" : "history archived; live state released"});
    for (auto iterator = current_.begin(); iterator != current_.end();) {
        if (std::get<0>(iterator->first) == job.task && std::get<1>(iterator->first) == job.release) {
            record_trace({"PATH_RETIRED",now_,iterator->first,{},0,0,0,"no transfer to another Job",
                          iterator->second,contract_.tasks.at(job.task).initial_slack.at(std::get<2>(iterator->first))});
            iterator = current_.erase(iterator);
        } else ++iterator;
    }
    for (auto iterator=credited_.begin();iterator!=credited_.end();) {
        if (std::get<0>(iterator->first)==job.task && std::get<1>(iterator->first)==job.release) iterator=credited_.erase(iterator);
        else ++iterator;
    }
    for (auto iterator = savings_.begin(); iterator != savings_.end();) {
        if (iterator->task == job.task && iterator->job == job.id) iterator = savings_.erase(iterator);
        else ++iterator;
    }
    for (auto iterator=overrun_nodes_.begin();iterator!=overrun_nodes_.end();) {
        if (iterator->task==job.task && iterator->job==job.id) iterator=overrun_nodes_.erase(iterator);
        else ++iterator;
    }
    for(auto iterator=overrun_debits_.begin();iterator!=overrun_debits_.end();){
        if(iterator->first.first.task==job.task && iterator->first.first.job==job.id)iterator=overrun_debits_.erase(iterator);else ++iterator;
    }
    for(auto iterator=unsettled_overruns_.begin();iterator!=unsettled_overruns_.end();){
        if(iterator->first.task==job.task && iterator->first.job==job.id)iterator=unsettled_overruns_.erase(iterator);else ++iterator;
    }
    for(auto iterator=settled_phases_.begin();iterator!=settled_phases_.end();)if(iterator->first.task==job.task&&iterator->first.job==job.id)iterator=settled_phases_.erase(iterator);else ++iterator;
    const auto retired = retired_release_.find(identity.first);
    if (retired == retired_release_.end() || retired->second < job.release)
        retired_release_[identity.first] = job.release;
    schedule_.erase(found);
    ++revision_;
}

bool ResidentIdentity::operator==(const ResidentIdentity& other) const {
    return std::tie(resource, rp, shell, rm, bitstream_sha256, configuration_id) ==
           std::tie(other.resource, other.rp, other.shell, other.rm, other.bitstream_sha256, other.configuration_id);
}
ResidencyLedger::ResidencyLedger(std::vector<ResidentIdentity> whitelist) : whitelist_(std::move(whitelist)) {
    if (whitelist_.empty()) throw std::invalid_argument("explicit RP/RM/bitstream identity whitelist required");
    for (const auto& target : whitelist_) {
        if (target.resource < 0 || target.rp < 0 || target.shell.empty() || target.rm.empty() ||
            target.bitstream_sha256.size() != 64 || !std::all_of(target.bitstream_sha256.begin(),target.bitstream_sha256.end(),[](char value) {
            return (value >= '0' && value <= '9') || (value >= 'a' && value <= 'f');
        })) throw std::invalid_argument("invalid configured RP/RM identity");
    }
}
void ResidencyLedger::begin(uint64_t config_id, ResidentIdentity target, bool rp_idle) {
    if (!config_id || config_id<=latest_identity_ || !pending_.empty() || !rp_idle ||
        std::find(whitelist_.begin(),whitelist_.end(),target) == whitelist_.end())
        throw std::invalid_argument("invalid configuration identity or Rec busy");
    latest_identity_=config_id;
    resident_.erase({target.resource,target.rp});
    pending_.emplace(config_id, std::move(target));
}
bool ResidencyLedger::complete(uint64_t config_id, bool success, bool restored) {
    const auto pending = pending_.find(config_id);
    if (pending == pending_.end()) return false;
    if (success && restored) resident_[{pending->second.resource,pending->second.rp}] = pending->second;
    pending_.erase(pending);
    return true;
}
void ResidencyLedger::invalidate(int resource, int rp) {
    for (auto iterator = resident_.begin(); iterator != resident_.end();) {
        if (iterator->first.first == resource && (rp < 0 || iterator->first.second == rp)) iterator = resident_.erase(iterator);
        else ++iterator;
    }
    for (auto iterator = pending_.begin(); iterator != pending_.end();) {
        if (iterator->second.resource == resource && (rp < 0 || iterator->second.rp == rp)) iterator = pending_.erase(iterator);
        else ++iterator;
    }
}
bool ResidencyLedger::reusable(const ResidentIdentity& target, bool idle, bool restartable) const {
    const auto current = resident_.find({target.resource,target.rp});
    return idle && restartable && current != resident_.end() && current->second == target;
}
}
