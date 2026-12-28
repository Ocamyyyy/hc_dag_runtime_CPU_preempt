#include "runtime/cpu_topology.h"
#include <algorithm>
#include <cerrno>
#include <fstream>
#include <map>
#include <pthread.h>
#include <sched.h>
#include <stdexcept>

std::vector<int> available_cpu_cores() {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (sched_getaffinity(0, sizeof(allowed), &allowed))
        throw std::runtime_error("sched_getaffinity failed");
    std::vector<int> result;
    for (int core = 0; core < CPU_SETSIZE; ++core)
        if (CPU_ISSET(core, &allowed)) result.push_back(core);
    return result;
}

CpuBinding bind_current_thread(int core) {
    CpuBinding result{core, -1, EINVAL};
    if (core >= 0 && core < CPU_SETSIZE) {
        cpu_set_t target;
        CPU_ZERO(&target);
        CPU_SET(core, &target);
        result.error = pthread_setaffinity_np(pthread_self(), sizeof(target), &target);
    }
    result.actual = sched_getcpu();
    if (!result.error && result.actual != core) result.error = EXDEV;
    return result;
}

RuntimeCpuTopology RuntimeCpuTopology::load(const std::string& path) {
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot read CPU topology: " + path);
    std::map<std::string, int> values;
    std::string line;
    while (std::getline(input, line)) {
        if (line.empty() || line.front() == '#') continue;
        const auto separator = line.find('=');
        if (separator == std::string::npos) throw std::runtime_error("invalid topology line");
        const auto key = line.substr(0, separator);
        const auto text = line.substr(separator + 1);
        std::size_t consumed = 0;
        const int core = std::stoi(text, &consumed);
        if (consumed != text.size() || !values.emplace(key, core).second)
            throw std::runtime_error("invalid/duplicate topology field");
    }
    if (values.size() != 4 && values.size() != 5) throw std::runtime_error("topology requires four fields plus optional housekeeping_core");
    RuntimeCpuTopology result{values.at("control_core"),
        {{values.at("compute_core_0"), values.at("compute_core_1")}}, values.at("device_core")};
    if (values.size() == 5) result.housekeeping_core = values.at("housekeeping_core");
    result.validate();
    return result;
}

void RuntimeCpuTopology::validate() const {
    const auto allowed = available_cpu_cores();
    if (allowed.size() < 3 || control_core == compute_cores[0] ||
        control_core == compute_cores[1] || compute_cores[0] == compute_cores[1])
        throw std::runtime_error("three distinct available control/compute CPU cores are required");
    for (int core : {control_core, compute_cores[0], compute_cores[1], device_core})
        if (std::find(allowed.begin(), allowed.end(), core) == allowed.end())
            throw std::runtime_error("configured CPU core is unavailable: " + std::to_string(core));
    if (device_core == compute_cores[0] || device_core == compute_cores[1])
        throw std::runtime_error("device worker must not share a compute core");
    if (housekeeping_core >= 0 && (housekeeping_core == control_core ||
        housekeeping_core == compute_cores[0] || housekeeping_core == compute_cores[1] ||
        housekeeping_core == device_core || std::find(allowed.begin(),allowed.end(),housekeeping_core) == allowed.end()))
        throw std::runtime_error("housekeeping core must be separate and available; IRQ affinity is not configured here");
}
