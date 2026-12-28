#pragma once
#include <array>
#include <string>
#include <vector>

struct CpuBinding {
    int target{-1};
    int actual{-1};
    int error{0};
};

std::vector<int> available_cpu_cores();
CpuBinding bind_current_thread(int core);

struct RuntimeCpuTopology {
    int control_core{-1};
    std::array<int, 2> compute_cores{{-1, -1}};
    int device_core{-1};
    int housekeeping_core{-1};
    static RuntimeCpuTopology load(const std::string& path);
    void validate() const;
};
