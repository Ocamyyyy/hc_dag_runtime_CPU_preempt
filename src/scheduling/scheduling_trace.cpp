#include "scheduling/formal_scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <ostream>

namespace chapter4 {
void FormalScheduler::write_trace(std::ostream& output) const {
    using Json = nlohmann::json;
    const std::string mode = mode_ == Mode::Baseline ? "Baseline" : mode_ == Mode::ConfigReuse ? "ConfigReuse" : "SlackReclaim";
    for (const auto& event : trace_) {
        Json row{{"schema", "chapter4-scheduling-trace-v1"}, {"mode", mode},
            {"parameter_version", contract_.parameter_version}, {"tick_ns", contract_.tick_ns},
            {"event", event.event}, {"logical_tick", event.time},
            {"task_id", std::get<0>(event.path)}, {"release_tick", std::get<1>(event.path)},
            {"path_id", std::get<2>(event.path)}, {"node_task_id", event.node.task},
            {"job_id", event.node.job}, {"node_id", event.node.node},
            {"soft_debit_ticks", event.debit}, {"candidate_execution_saving_ticks", event.execution_candidate},
            {"candidate_configuration_saving_ticks", event.configuration_candidate},
            {"certified_saving_ticks", 0}, {"used_saving_ticks", 0},
            {"detail", event.detail}, {"hardware_certified", false}};
        output << row.dump() << '\n';
    }
}
}
