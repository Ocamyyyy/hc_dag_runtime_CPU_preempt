#pragma once
#include "backend/execution_registry.h"
#include "fpga_device_driver.h"

struct csa_fpga_hw_ops;

struct CsaFpgaOptions {
    std::string fft_contract_path;
    std::string m2_contract_path;
    unsigned timeout_ms{2000};
    int device_cpu_core{-1};
};

enum class CsaFpgaError {
    HARDWARE_FAILED = 2200, IO_FAILED, INVALID_BATCH,
    DEADLINE_EXPIRED, CANCELLED, SESSION_QUARANTINED
};

class CsaFpgaDeviceDriver final : public IFpgaDeviceDriver {
public:
    CsaFpgaDeviceDriver(CsaFpgaOptions options,
                       std::shared_ptr<const ExecutionRegistry> registry);
    ~CsaFpgaDeviceDriver() override;
    bool initialize() override;
    bool configure_async(ReconfigurationRequest, CompletionCallback) override;
    bool execute_async(ExecutionRequest request, CompletionCallback callback) override;
    bool reset_rp(int, int) override;
    bool cancel(uint64_t request_id) override;
    void shutdown() override;
    bool quarantined() const;
    bool supports(const ExecutionRequest& request) const;
    bool is_callback_thread() const override;

    static std::shared_ptr<CsaFpgaDeviceDriver> with_test_ops(
        std::shared_ptr<const ExecutionRegistry> registry,
        std::shared_ptr<const csa_fpga_hw_ops> ops, std::shared_ptr<void> context);
private:
    class Impl;
    explicit CsaFpgaDeviceDriver(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
