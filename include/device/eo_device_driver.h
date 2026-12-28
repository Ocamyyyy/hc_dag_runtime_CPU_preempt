#pragma once
#include "applications/eo.h"
#include "fpga_device_driver.h"

class EoDeviceDriver final : public IFpgaDeviceDriver {
public:
    EoDeviceDriver(std::shared_ptr<EoSession> session,
                   std::shared_ptr<const ExecutionRegistry> registry,
                   EoMapping mapping, int device_core);
    ~EoDeviceDriver() override;
    bool initialize() override;
    bool execute_async(ExecutionRequest request, CompletionCallback callback) override;
    bool configure_async(ReconfigurationRequest, CompletionCallback) override { return false; }
    bool reset_rp(int, int) override { return false; }
    bool resident_configuration(const ExecutionTarget& target) const override;
    bool is_callback_thread() const override;
    void shutdown() override;
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
