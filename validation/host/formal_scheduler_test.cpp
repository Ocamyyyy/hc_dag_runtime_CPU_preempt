#include "scheduling/formal_scheduler.h"
#include "icraft-xir/utils/json.hpp"
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

namespace {
using Json = nlohmann::json;
using namespace chapter4;
void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
Schedule decode(const Json& rows) {
    Schedule schedule;
    for (const auto& row : rows) {
        JobSnapshot job;
        job.task = row.at("task"); job.id = row.at("job"); job.release = row.at("release");
        job.completed = row.at("completed").get<std::set<int>>();
        for (auto iterator = row.at("predictions").begin(); iterator != row.at("predictions").end(); ++iterator) {
            Prediction prediction;
            for (const auto& interval : iterator->at("cpu")) prediction.cpu.push_back({interval.at(0), interval.at(1)});
            if (iterator->contains("device")) {
                prediction.device = Interval{iterator->at("device").at(0), iterator->at("device").at(1)};
                prediction.config_end = iterator->at("config_end");
            }
            job.predictions[std::stoi(iterator.key())] = prediction;
        }
        schedule[{job.task, job.id}] = job;
    }
    return schedule;
}
void compare(const Schedule& actual, const Schedule& expected) {
    require(actual.size() == expected.size(), "planner Job count");
    for (const auto& entry : expected) {
        const auto& result = actual.at(entry.first);
        require(result.predictions.size() == entry.second.predictions.size(), "planner node count");
        for (const auto& node : entry.second.predictions) {
            const auto& predicted = result.predictions.at(node.first);
            const auto& reference = node.second;
            const std::string identity = std::to_string(entry.first.first) + ":" + std::to_string(entry.first.second) + ":" + std::to_string(node.first);
            require(predicted.cpu.size() == reference.cpu.size(), "CPU preemption intervals " + identity);
            for (size_t index = 0; index < reference.cpu.size(); ++index)
                require(predicted.cpu[index].start == reference.cpu[index].start && predicted.cpu[index].end == reference.cpu[index].end,
                        "CPU prediction " + identity);
            require(predicted.device.has_value() == reference.device.has_value(), "device type " + identity);
            if (reference.device) require(predicted.device->start == reference.device->start &&
                predicted.device->end == reference.device->end && predicted.config_end == reference.config_end, "RP/NPU prediction " + identity);
        }
    }
}

void differential(const Contract& contract, const Json& fixture) {
    require(fixture.at("reference_commit") == "8cddf3bcf70299b9098b9e36d494c21c979d5ca8", "oracle revision");
    require(fixture.at("interface_file_sha256") == contract.source_sha256, "oracle input fingerprint");
    for (const auto& test : fixture.at("planner")) {
        Schedule input;
        for (const auto& release : test.at("releases")) {
            JobSnapshot job;
            job.task = release.at(0); job.id = release.at(1); job.release = release.at(2);
            input[{job.task, job.id}] = job;
        }
        compare(predict_hard(contract, input, 0), decode(test.at("expected")));
    }
    for (const auto& test : fixture.at("admissions")) {
        const Tick now = test.at("now");
        const auto schedule = decode(test.at("schedule"));
        for (const auto& windows : test.at("windows")) {
            const JobKey key{windows.at("task"), windows.at("job")};
            const auto& job = schedule.at(key);
            const auto actual = waiting_windows(contract.tasks.at(key.first), &job, job.release, now);
            require(actual.size() == windows.at("values").size(), "window count");
            for (const auto& interval : actual) {
                const auto expected = windows.at("values").at(std::to_string(interval.first));
                require(interval.second.start == expected.at(0) && interval.second.end == expected.at(1), "waiting window lower/LST boundary");
            }
        }
        FormalScheduler scheduler(contract);
        scheduler.update(schedule, now);
        unsigned index = 0;
        for (const auto& action : test.at("actions")) {
            Candidate candidate{action.at("kind") == "fpga" ? ActionKind::Fpga : ActionKind::Npu,
                                action.at("resource"), action.at("duration"), action.at("rec")};
            const auto admission = scheduler.assess(candidate);
            const auto& expected = action.at("debits");
            require(admission.accepted == !expected.is_null(), "unified accept/reject");
            if (!admission.accepted) continue;
            require(admission.debits.size() == expected.size(), "shared path cost count");
            for (size_t row = 0; row < admission.debits.size(); ++row) {
                const auto& actual = admission.debits[row];
                const PathKey key{expected[row]["key"][0], expected[row]["key"][1], expected[row]["key"][2]};
                require(actual.key == key && actual.cost == expected[row]["cost"] && actual.future == expected[row]["future"],
                        "overlap union / Rec carry-in / future reservation");
            }
            require(scheduler.commit(admission, "action-" + std::to_string(index++)), "ordered commit");
            require(!scheduler.commit(admission, "duplicate"), "stale quote rejected");
        }
    }
}

void invariants(const Contract& contract, const Json& fixture) {
    require(union_length({{0, 5}, {2, 8}, {8, 9}, {4, 4}}) == 9, "interval union");
    require(contract.tasks.at(0).nodes.size() == 8 && contract.tasks.at(1).nodes.size() == 31 && contract.tasks.at(2).nodes.size() == 6,
            "new formal task graphs, not historical graphs");
    require(!contract.tasks.at(2).deadline, "Soft deadline must not be fabricated");
    FormalScheduler scheduler(contract, Mode::SlackReclaim);
    auto schedule = decode(fixture.at("planner").at(0).at("expected"));
    scheduler.update(schedule, 14800);
    const auto future = scheduler.assess({ActionKind::Npu,20,6500,0});
    require(future.accepted, "future path test must be accepted");
    {
        require(scheduler.commit(future,"future"), "future commit");
        const auto reservations = scheduler.future_reservations();
        require(!reservations.empty(), "future reservation test cannot be vacuous");
        scheduler.update(schedule, 14801);
        require(scheduler.future_reservations() == reservations, "replan cannot erase future reservation");
        for (const auto& entry : reservations) {
            scheduler.materialize(std::get<0>(entry.first), std::get<1>(entry.first));
            const auto initial = contract.tasks.at(std::get<0>(entry.first)).initial_slack.at(std::get<2>(entry.first));
            require(scheduler.remaining(entry.first) == initial - entry.second, "future inheritance");
        }
    }
    schedule.at({0,1}).completed.insert(0);
    scheduler.update(schedule, 14802);
    const auto initial = scheduler.remaining({0,0,0});
    const auto& node = contract.tasks.at(0).nodes.at(0);
    const Saving saving{{0,1,0},node.execution,node.execution-1,node.reconfiguration,0,true,true,true};
    scheduler.record_saving(saving);
    scheduler.record_saving(saving);
    require(scheduler.remaining({0,0,0}) == initial, "uncertified saving not credited");
    std::ostringstream output;
    scheduler.write_trace(output);
    size_t candidates = 0;
    std::istringstream lines(output.str());
    std::string line;
    while (std::getline(lines,line)) if (Json::parse(line).at("event") == "SAVING_CANDIDATE_ONLY") ++candidates;
    require(candidates == 2, "saving once for each of two affected paths");
    scheduler.record_overrun({0,1,0},node.execution+1,node.execution);
    require(!scheduler.soft_enabled() && !scheduler.assess({ActionKind::Npu,20,1,0}).accepted, "overrun freezes Soft");
    ResidentIdentity target{10,0,"shell-sha","FFT",std::string(64,'a')};
    auto different = target; different.rm = "NMS"; different.bitstream_sha256 = std::string(64,'b');
    ResidencyLedger resident({target,different});
    require(!resident.reusable(target,true,true), "planned RM not resident");
    resident.begin(1,target,true);
    require(!resident.reusable(target,true,true), "CONFIG_BEGIN not COMPLETE");
    require(resident.complete(1,true,true) && resident.reusable(target,true,true), "confirmed restored RM reusable");
    require(!resident.complete(1,true,true), "old config completion rejected");
    require(!resident.reusable(target,false,true) && !resident.reusable(target,true,false), "reuse requires idle/restartable");
    require(!resident.reusable(different,true,true), "different RM requires CONFIG");
    resident.begin(2,different,true); resident.complete(2,false,false);
    require(!resident.reusable(target,true,true) && !resident.reusable(different,true,true), "config failure invalidates");
    resident.begin(3,target,true); resident.invalidate(10);
    require(!resident.complete(3,true,true), "reset invalidates pending config identity");
}

void policies(const Contract& contract, const Json& fixture) {
    for (const auto& test : fixture.at("policies")) {
        Contract configured = contract;
        auto& soft = configured.tasks.at(2);
        for (const auto& item : test.at("soft_nodes")) {
            auto& node = soft.nodes.at(item.at("id").get<int>());
            node.type = item.at("type") == "cpu" ? NodeType::CPU : item.at("type") == "fpga" ? NodeType::FPGA : NodeType::NPU;
            node.resource = item.at("resource").is_null() ? -1 : item.at("resource").get<int>();
            node.execution = item.at("execution"); node.reconfiguration = item.at("rec");
            node.rm = item.at("rm").is_null() ? "" : item.at("rm").get<std::string>();
        }
        soft.analyze();
        FormalScheduler scheduler(configured);
        auto schedule = decode(fixture.at("planner").at(0).at("expected"));
        scheduler.update(schedule,0);
        SoftQueues queues;
        for (const auto& item : test.at("entries")) {
            SoftReady ready;
            ready.node = {item.at("task"),item.at("job"),item.at("node")};
            ready.release = item.at("release"); ready.remaining = item.at("remaining");
            ready.completed_nodes = item.at("completed"); ready.latest_valid_release = item.at("latest").get<Tick>();
            queues[{ready.node.task,ready.node.node}].push_back(ready);
        }
        std::map<int,std::string> resident;
        for (auto iterator = test.at("resident").begin(); iterator != test.at("resident").end(); ++iterator)
            resident[std::stoi(iterator.key())] = iterator.value().get<std::string>();
        const PolicyWeights weights{1,1,.5,.5,.25,.25};
        const std::set<int> idle{0,1,10,11,20};
        const auto decision = scheduler.select_cpu_fpga(queues,idle,resident,test.at("rec_idle"),weights);
        require(decision.cpu.size() == test.at("cpu").size(),"utility CPU count");
        for (size_t index = 0; index < decision.cpu.size(); ++index) {
            const auto& actual = decision.cpu[index];
            const auto& expected = test.at("cpu")[index];
            require(actual.resource == expected[0] && actual.instances.front() == Ref{expected[1],expected[2],expected[3]},"CPU AoI/progress/queue/cost tie-break");
        }
        const auto& expected = test.at("fpga");
        require(decision.fpga.has_value() == !expected.is_null(),"FPGA utility existence");
        if (decision.fpga) {
            require(decision.fpga->resource == expected.at("resource") &&
                decision.fpga->instances.front().node == expected.at("node") &&
                decision.fpga->instances.size() == expected.at("jobs").size(),"FPGA normalized batch/reuse choice");
            for (size_t index = 0; index < decision.fpga->instances.size(); ++index)
                require(decision.fpga->instances[index].job == expected.at("jobs")[index],"FIFO batch prefix");
            require(scheduler.commit(decision.fpga->admission,"fpga-batch"),"commit batch before NPU");
        }
        const auto npu = scheduler.select_npu(queues,idle,weights);
        require(npu && npu->instances.front().task == 2 && npu->instances.front().node == 2,"NPU fresh unified ledger check");
        require(scheduler.commit(npu->admission,"npu-action"),"NPU commit shares FPGA revision/ledger");
    }
}

void completion_replan() {
    Contract contract;
    contract.cpus = {0,1}; contract.rps = {10,11}; contract.npus = {20}; contract.rec = 99;
    Task task;
    task.id = task.priority = 0; task.hard = true; task.period = 100; task.deadline = 50;
    Node cpu; cpu.id = 0; cpu.type = NodeType::CPU; cpu.resource = 0; cpu.execution = 8; cpu.minimum_execution = 3;
    Node npu; npu.id = 1; npu.type = NodeType::NPU; npu.resource = 20; npu.execution = 5; npu.predecessors = {0};
    Node consumer = cpu; consumer.id = 2; consumer.execution = 2; consumer.minimum_execution = 2; consumer.predecessors = {1};
    task.nodes = {{0,cpu},{1,npu},{2,consumer}}; task.analyze();
    task.initial_slack = {{0,35}}; contract.tasks[0] = task;
    JobSnapshot job; job.task = 0; job.id = 1;
    Schedule original{{{0,1},job}};
    const auto baseline = predict_hard(contract,original,0);
    require(baseline.at({0,1}).predictions.at(1).device->start == 8,"baseline conservative start");
    original = baseline;
    auto& completed = original.at({0,1});
    completed.completed.insert(0);
    completed.predictions.at(0).cpu = {{0,3}};
    completed.cpu_service[0] = 3;
    completed.executed_cpu_intervals[0] = {{0,3}};
    const auto early = predict_hard(contract,original,3);
    require(early.at({0,1}).predictions.at(1).device->start == 3,"actual early completion releases successor immediately");
    const auto in_flight = predict_hard(contract,early,4,{{20,8,0,Ref{0,1,1}}});
    require(in_flight.at({0,1}).predictions.at(1).device->start == 3 &&
            in_flight.at({0,1}).predictions.at(1).device->end == 8 &&
            in_flight.at({0,1}).predictions.at(2).cpu.front().start == 8,"in-flight NPU occupancy/start preserved");
    original = baseline;
    original.at({0,1}).cpu_service[0] = 4;
    original.at({0,1}).executed_cpu_intervals[0] = {{0,2},{3,5}};
    const auto residual = predict_hard(contract,original,5);
    const auto& intervals = residual.at({0,1}).predictions.at(0).cpu;
    require(intervals.size() == 3 && intervals.back().start == 5 && intervals.back().end == 9,
            "CPU received service retained; preempted gap is not service");
    FormalScheduler scheduler(contract);
    scheduler.update(early,3);
    bool rejected = false;
    try { scheduler.update({},4); } catch (const std::invalid_argument&) { rejected = true; }
    require(rejected,"replan cannot discard unfinished Hard Job");
    scheduler.update(in_flight,4);
    require(scheduler.assess({ActionKind::Npu,20,1,1}).reason == "INVALID_ACTION","NPU cannot occupy Rec");
}

void model_projection(const Contract& contract) {
    for (const auto& entry : contract.tasks) {
        std::map<std::string,ExecutionBinding> bindings;
        for (const auto& node : entry.second.nodes) {
            ExecutionBinding binding;
            binding.function_id = 9000;
            binding.physical_cpu = node.second.type == NodeType::CPU ? 42 : -1;
            binding.selected_cpu_resource = 0;
            if (node.second.type == NodeType::FPGA) {
                binding.rp_id = node.second.resource == 10 ? 0 : 1;
                binding.configuration_id = 1;
            }
            bindings[node.second.external_id] = binding;
        }
        const auto prototype = instantiate_template(contract,entry.first,bindings);
        require(prototype.nodes.size() == entry.second.nodes.size(),"reuse original TaskTemplate, not new Runtime model");
        require(prototype.period_us == entry.second.period*1000,"explicit tick-to-runtime scale");
        for (const auto& node : prototype.nodes) if (node.node_type == NodeType::CPU)
            require(node.assigned_cpu_core == 42,"logical CPU resource is not inferred as Linux affinity");
        bindings.erase(bindings.begin());
        bool rejected = false;
        try { instantiate_template(contract,entry.first,bindings); } catch (const std::invalid_argument&) { rejected = true; }
        require(rejected,"unbound application node rejected, no fake execution");
    }
    FormalScheduler scheduler(contract);
    const auto admission = scheduler.assess({ActionKind::Npu,20,1,0});
    require(admission.accepted,"zero-cost oracle quote");
    auto tampered = admission;
    tampered.debits.push_back({{0,0,0},1,false});
    require(!scheduler.commit(tampered,"tampered"),"forged debit list rejected");
    require(scheduler.commit(admission,"valid"),"valid unchanged quote accepted");
    require(!scheduler.commit(admission,"valid"),"duplicate action ID/quote rejected");
}
}

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::invalid_argument("repository root required");
        const std::string root = argv[1];
        const auto contract = chapter4::Contract::load(root + "/config/scheduling/chapter4/runtime_interface.json",
            "23a818c1c728888cf88f24cd02dc81d301129aaa02fd7ae88e479abd673870b0");
        std::ifstream input(root + "/validation/host/fixtures/chapter4/oracle.json");
        const auto fixture = Json::parse(input);
        differential(contract, fixture);
        invariants(contract, fixture);
        policies(contract, fixture);
        completion_replan();
        model_projection(contract);
        {
            const auto frozen=FrozenDeployment::load(root+"/references/chapter4/r22_qha93608_board_candidate_20261231");
            FormalScheduler feedback(frozen.contract);feedback.enable_actual_feedback();
            JobSnapshot job;job.task=0;job.id=1;job.release=0;
            auto schedule=predict_hard(frozen.contract,{{{0,1},job}},0);
            feedback.update(schedule,0);
            const auto key=PathKey{0,0,0};const auto initial=feedback.remaining(key);
            const Tick budget=frozen.contract.tasks.at(0).nodes.at(0).execution;
            for(const auto& observation:std::vector<std::pair<Tick,Tick>>{{budget-1,0},{budget+1,1},{budget+3,3},{budget+3,3}}){
                feedback.record_overrun({0,1,0},observation.first,budget);
                require(feedback.remaining(key)==initial-observation.second,"frozen PhaseAccounting incremental debit: 0,1,2,0");
            }
            feedback.settle_phase({0,1,0},false,budget+3,budget);
            feedback.settle_phase({0,1,0},false,budget+3,budget);
            require(feedback.remaining(key)==initial-3,"frozen repeated phase settlement must not double debit");
            auto baseline=frozen.contract;baseline.frozen_wait_window_feedback=false;
            FormalScheduler reference(baseline);reference.update(schedule,0);
            FormalScheduler selected(frozen.contract);selected.enable_actual_feedback();selected.update(schedule,0);
            const auto old=reference.assess({ActionKind::Npu,20,1,0});
            const auto quote=selected.assess({ActionKind::Npu,20,1,0});
            require(old.accepted==quote.accepted&&old.debits.size()==quote.debits.size(),"frozen feedback retains waiting-window admission charges");
            for(size_t index=0;index<old.debits.size();++index)
                require(old.debits[index].key==quote.debits[index].key&&old.debits[index].cost==quote.debits[index].cost,"waiting-window costs not replaced by full-duration all-path charges");
        }
        std::cout << "formal kernel PASS: 3 Hard predictions; 24 windows; 72 ordered FPGA/NPU admissions; 6 utility selections; shadow/reuse invariants\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "formal kernel FAIL: " << error.what() << '\n';
        return 1;
    }
}
