#pragma once
#include "backend/execution_registry.h"
#include "fpga_types.h"

enum class CsaMapping { M1, M2, M3 };
enum class SarDataMode { Normal, ReferenceReplay };
enum class SarReferenceStorage { VERIFIED_FILE, SEALED_MEMORY, HYBRID_BOUNDED };
class SarOutputArchive;

class SarReferenceData {
public:
    static std::shared_ptr<SarReferenceData> load(const std::string& manifest,
                                                 const std::string& data_root,
                                                 SarReferenceStorage storage = SarReferenceStorage::VERIFIED_FILE,
                                                 int archive_core = -1, unsigned output_slots = 2);
    std::shared_ptr<BufferStorage> job_view(const std::string& asset) const;
    int64_t preload_us{0};
    uint64_t loaded_bytes{0};
    uint64_t resident_copy_bytes{0};
    std::string manifest_sha256;
    bool archive_healthy() const;
    bool outputs_complete() const;
    bool finish_archive();
    void prepare_bounded_outputs(int archive_core, unsigned output_slots = 2);
    void bind_cached_outputs(std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>& payloads,
                             const std::string& directory) const;
private:
    std::map<std::string,std::shared_ptr<BufferStorage>> inputs_;
    SarReferenceStorage storage_{SarReferenceStorage::VERIFIED_FILE};
    std::shared_ptr<SarOutputArchive> archive_;
};

TaskTemplate build_sar_task(CsaMapping mapping, int cpu_resource, int cpu_core,
                            int fpga_resource, int64_t deadline_us);
std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>
    bind_sar_payloads(const std::string& input_directory, const std::string& output_directory,
                      bool peak_safe, SarDataMode mode,
                      std::shared_ptr<const SarReferenceData> references = {});

bool register_csa_cpu_functions(ExecutionRegistry& registry, int cpu_resource, int cpu_core);
bool register_csa_fpga_functions(ExecutionRegistry& registry, int fpga_resource,
                                 const std::string& domain = "fpga0.shared-dma-router",
                                 int rp_id = -1,int configuration_id = -1,bool rp_phase_handoff = false);
std::vector<RpCompatibilityEntry> csa_static_compatibility(int fpga_resource);
TaskTemplate build_csa_task(CsaMapping mapping, int cpu_resource, int cpu_core,
                            int fpga_resource, int64_t deadline_us);
bool register_csa_cpu_resource(ExecutionRegistry& registry, int cpu_resource, int cpu_core);
std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>>
    bind_csa_payloads(const std::string& input_directory, const std::string& new_output_directory,
                      bool peak_safe);
