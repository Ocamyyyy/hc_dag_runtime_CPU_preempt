#pragma once
#include "applications/eo.h"
#include "fpga_device_driver.h"

struct EoFirmwareBinding {
    int resource_id{-1},rp_id{-1},function_id{-1},configuration_id{-1};
    std::string basename,sha256,rm;
    uint64_t bytes{0};
};

struct DeviceWorkerStatistics {
    std::string name;
    int target_core{-1}, actual_core{-1}, affinity_error{0};
    uint64_t accepted{0}, completed{0}, peak_pending{0};
};

class EoDeviceDriver final : public IFpgaDeviceDriver {
public:
    EoDeviceDriver(std::shared_ptr<EoSession> session,
                   std::shared_ptr<const ExecutionRegistry> registry,
                   EoMapping mapping, int device_core,std::vector<EoFirmwareBinding> firmware = {});
    ~EoDeviceDriver() override;
    bool initialize() override;
    bool execute_async(ExecutionRequest request, CompletionCallback callback) override;
    bool configure_async(ReconfigurationRequest, CompletionCallback) override;
    bool verify_residency_async(ReconfigurationRequest, CompletionCallback) override;
    bool reset_rp(int, int) override { return false; }
    bool resident_configuration(const ExecutionTarget& target) const override;
    bool is_callback_thread() const override;
    void shutdown() override;
    std::vector<DeviceWorkerStatistics> statistics() const;
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
