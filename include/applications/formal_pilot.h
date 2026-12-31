#pragma once
#include "model/scheduling_contract.h"
#include "runtime/cpu_topology.h"

struct PilotRmBinding {
    int rp_id{-1};
    int configuration_id{-1};
};
using PilotRmBindings = std::map<std::pair<int,std::string>,PilotRmBinding>;

void apply_formal_functional_profile(chapter4::FrozenDeployment& deployment,
    const std::string& profile_path,const std::string& parameter_path);

void apply_formal_pilot_phases(chapter4::FrozenDeployment& deployment,
    const std::map<int,chapter4::Tick>& offsets);

std::map<int,std::shared_ptr<const TaskTemplate>> build_formal_pilot_tasks(
    const chapter4::FrozenDeployment& deployment, const RuntimeCpuTopology& topology,
    const PilotRmBindings& configurations);

std::map<int,unsigned> formal_pilot_release_counts(const chapter4::FrozenDeployment& deployment,
    bool single_job, chapter4::Tick window_end, const chapter4::FiniteReleasePlan* finite = nullptr);
