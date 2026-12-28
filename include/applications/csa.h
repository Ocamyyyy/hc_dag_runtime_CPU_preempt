#pragma once
#include "backend/execution_registry.h"
#include "fpga_types.h"

enum class CsaMapping { M1, M2, M3 };

bool register_csa_cpu_functions(ExecutionRegistry& registry, int cpu_resource, int cpu_core);
bool register_csa_fpga_functions(ExecutionRegistry& registry, int fpga_resource,
                                 const std::string& domain = "fpga0.shared-dma-router");
std::vector<RpCompatibilityEntry> csa_static_compatibility(int fpga_resource);
TaskTemplate build_csa_task(CsaMapping mapping, int cpu_resource, int cpu_core,
                            int fpga_resource, int64_t deadline_us);
bool register_csa_cpu_resource(ExecutionRegistry& registry, int cpu_resource, int cpu_core);
std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>>
    bind_csa_payloads(const std::string& input_directory, const std::string& new_output_directory,
                      bool peak_safe);
