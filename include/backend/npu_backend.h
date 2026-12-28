#pragma once
#include "backend/execution_registry.h"
#include "fpga_device_driver.h"

class NpuBackend final : public ExecutionBackend {
public:
    NpuBackend(std::shared_ptr<IFpgaDeviceDriver> driver,
               std::shared_ptr<const ExecutionRegistry> registry);
    ~NpuBackend() override;
    bool initialize() override;
    SubmitStatus submit(ExecutionRequest request, CompletionCallback callback) override;
    void shutdown() override;
    std::string backend_name() const override { return "NpuBackend"; }
    bool is_preemptable() const override { return false; }
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
