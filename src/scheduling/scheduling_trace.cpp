#include "scheduling/formal_scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <ostream>

namespace chapter4 {
std::string FormalScheduler::trace_row(const Trace& event) const {
    using Json = nlohmann::json;
    const std::string mode = mode_ == Mode::Baseline ? "Baseline" : mode_ == Mode::ConfigReuse ? "ConfigReuse" : "SlackReclaim";
        Json row{{"schema", "chapter4-scheduling-trace-v1"}, {"mode", mode},
            {"parameter_version", contract_.parameter_version}, {"tick_ns", contract_.tick_ns},
            {"event", event.event}, {"logical_tick", event.time},
            {"task_id", std::get<0>(event.path)}, {"release_tick", std::get<1>(event.path)},
            {"path_id", std::get<2>(event.path)}, {"node_task_id", event.node.task},
            {"job_id", event.node.job}, {"node_id", event.node.node},
            {"soft_debit_ticks", event.debit}, {"candidate_execution_saving_ticks", event.execution_candidate},
            {"remaining_path_slack_ticks",event.remaining_budget}, {"initial_path_slack_ticks",event.initial_budget},
            {"candidate_configuration_saving_ticks", event.configuration_candidate},
            {"certified_saving_ticks", event.certified}, {"used_saving_ticks", event.used},
            {"feedback_certificate",feedback_ ? "PRIORITY_RESOURCE_OR_SERIAL_ENVELOPE_V2" : "NONE"},
            {"detail", event.detail}, {"hardware_certified", false}};
    const bool loss=event.event=="PATH_OVERRUN_DEBIT";
    row["overrun_debit_ticks"]=loss?event.debit:0;
    row["before_path_slack_ticks"]=event.event=="PATH_RECLAIM"?event.remaining_budget-event.certified:
        event.event=="PATH_DEBIT" || loss?event.remaining_budget+event.debit:event.remaining_budget;
    row["execution_delta_ticks"]=loss && event.detail.rfind("execution",0)==0?-event.debit:event.execution_candidate;
    row["configuration_delta_ticks"]=loss && event.detail.rfind("configuration",0)==0?-event.debit:event.configuration_candidate;
    return row.dump();
}

void FormalScheduler::record_trace(Trace event) {
    if (trace_sink_) trace_sink_(trace_row(event));
    if (trace_.size() >= 8192) { trace_.pop_front(); ++trace_evictions_; }
    trace_.push_back(std::move(event));
}

void FormalScheduler::write_trace(std::ostream& output) const {
    for (const auto& event : trace_) output << trace_row(event) << '\n';
}
}
