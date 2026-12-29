#pragma once
#include "applications/eo.h"
#include "fpga_device_driver.h"

struct EoFirmwareBinding {
    int resource_id{-1},rp_id{-1},function_id{-1},configuration_id{-1};
    std::string basename,sha256,rm;
    uint64_t bytes{0};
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
    bool reset_rp(int, int) override { return false; }
    bool resident_configuration(const ExecutionTarget& target) const override;
    bool is_callback_thread() const override;
    void shutdown() override;
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
