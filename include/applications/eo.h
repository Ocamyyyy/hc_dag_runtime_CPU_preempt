#pragma once
#include "backend/execution_registry.h"
#include "fpga_device_driver.h"
#include <array>
#include <map>

class EoReferenceData {
public:
    static std::shared_ptr<EoReferenceData> load(const std::string& root,const std::string& manifest);
    void prepare(const std::string& output_directory,bool preload_timing_outputs=false);
    void bind(int task_id,std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>& payloads) const;
    std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> instantiate(int task_id,const std::string& output_directory) const;
    void attach_timing_context(int task_id,std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>& payloads) const;
    ExecutionResult timing_output(const ExecutionRequest& request) const;
    std::string manifest_sha256;
private:
    std::map<std::string,std::shared_ptr<BufferStorage>> assets_;
    std::map<std::string,std::string> hashes_;
    std::map<std::string,BufferView> inputs_;
    bool prepared_{false};
};

enum class EoFunction { PREPARE = 300, IMAGE_MAKE = 310, JOIN_TRANSFER = 320, JOIN = 321, INPUT_UPLOAD = 322,
                        YOLOV5 = 330, DECODE = 340, NMS = 350 };

struct EoMapping {
    std::array<int, 2> cpu_resources{{0, 1}};
    std::array<int, 2> cpu_cores{{1, 2}};
    std::array<bool, 2> fpga_image{{false, false}};
    bool fpga_nms{false};
    bool formal_shared_device{false};
    bool fft_npu_window{false};
    bool npu_timing{false};
    int image_resource{40}, nms_resource{41}, npu_resource{50};
    int64_t period_us{30000000}, deadline_us{30000000}, offset_us{0};
    bool rp_phase_handoff{false};
    bool rp_image_phases{false};
};

struct EoFftNpuProbeResult {
    bool success{false}, triggered{false}, missed_window{false};
    unsigned layers_before{0}, layers_after{0}, expected_layers{0};
    uint64_t npu_run_ns{0}, npu_complete_ns{0}, layer_before_ns{0}, mm2s_begin_ns{0},
        dma_complete_ns{0}, layer_after_ns{0};
    std::array<std::vector<int8_t>,3> heads;
    std::map<std::string,uint64_t> timeline;
    bool current_instance_verified{false};
    bool dma_busy_progress_verified{false};
    std::vector<std::map<std::string,uint64_t>> busy_samples;
    std::vector<std::map<std::string,uint64_t>> frames;
    unsigned requested_frames{1},completed_frames{0};
    std::string failure_stage;
    std::string error;
};
bool eo_probe_dma_busy_progress(const EoFftNpuProbeResult& result);

struct EoDualRpProbeResult {
    bool success{false};
    unsigned phase{0};
    uint64_t generation{0};
    uint32_t rx_status_at_park{0},rx_status_before_restore{0};
    std::map<std::string,uint64_t> timeline;
    std::array<uint32_t,10> writer{};
    std::array<uint32_t,10> writer_at_delivery{};
    std::string error;
};
struct EoLocalDprResult {
    bool success{false};
    std::map<std::string,uint64_t> timeline;
    uint32_t writer_before{0},writer_after{0};
    std::string error;
};

class EoSession {
public:
    explicit EoSession(std::string new_output_directory, bool experimental_npu_dpr = false);
    virtual ~EoSession();
    virtual bool initialize();
    virtual void shutdown();
    bool healthy() const;
    bool fpga_residency_known() const;
    bool configure_soft_model(std::string json_path,std::string raw_path);
    virtual bool supports_soft_model() const;
    bool configure_shared_device(std::string firmware_root);
    bool configure_fft_npu_window(bool enabled);
    bool configure_rp_phase_handoff(bool enabled);
    bool configure_rp_image_phases(bool enabled);
    bool configure_lease_checkpoints(bool enabled);
    bool configure_npu_timing(bool enabled);
    virtual bool shared_device() const;
    virtual FpgaDriverResult configure(const ReconfigurationRequest& request,const std::string& basename,
                               uint64_t bytes,const std::string& sha256,const std::string& rm);
    virtual ExecutionResult execute(const ExecutionRequest& request);
    EoFftNpuProbeResult fft_npu_probe(const std::vector<uint8_t>& input,
                                     std::vector<uint8_t>& output, bool overlap, unsigned frames = 1);
    EoDualRpProbeResult dual_rp_probe(const std::vector<uint8_t>& input,std::vector<uint8_t>& output,
                                    const std::vector<uint8_t>& image,std::vector<uint8_t>& image_output,
                                    bool handoff,int fft_mode=-1);
    EoLocalDprResult image_local_dpr_probe(const std::vector<uint8_t>& input,std::vector<uint8_t>& baseline,
        std::vector<uint8_t>& output,const std::string& basename,uint64_t bytes,const std::string& sha);
    virtual FpgaDriverResult verify_residency(const ReconfigurationRequest&,const std::string& rm);
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

bool eo_sdk_available();
std::vector<std::string> eo_cpu_mapping_errors(const TaskTemplate& task);
bool eo_invocation_extent_valid(const ExecutionRequest& request, bool shared_device);
bool register_eo_functions(ExecutionRegistry& registry, const EoMapping& mapping,
                            std::shared_ptr<EoSession> session);
TaskTemplate build_eo_task(const EoMapping& mapping);
TaskTemplate build_eo_formal_task(const EoMapping& mapping);
std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>> bind_eo_formal_payloads(unsigned image_index);
std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>
    bind_eo_private_payloads(unsigned image_index,const std::string& output_directory);
TaskTemplate build_soft_eo_task(const EoMapping& mapping);
TaskTemplate build_soft_eo_formal_task(const EoMapping& mapping);
std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>
    bind_soft_eo_formal_payloads(std::shared_ptr<BufferStorage> encoded_image);
bool register_soft_eo_cpu_functions(ExecutionRegistry& registry, const EoMapping& mapping);
bool register_soft_eo_npu_function(ExecutionRegistry& registry,const EoMapping& mapping,
                                   std::shared_ptr<EoSession> session);
std::vector<RpCompatibilityEntry> eo_resident_compatibility(const EoMapping& mapping);
std::unordered_map<std::string, std::shared_ptr<const ExecutionPayload>>
    bind_eo_payloads(unsigned image_index);
