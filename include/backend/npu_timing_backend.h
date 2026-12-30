#pragma once
#include "backend/execution_registry.h"

class NpuTimingBackend final : public ExecutionBackend {
public:
    using ReferenceDelivery = std::function<ExecutionResult(const ExecutionRequest&)>;
    NpuTimingBackend(std::shared_ptr<const ExecutionRegistry> registry,
                     ReferenceDelivery delivery,int control_core=-1);
    ~NpuTimingBackend() override;
    bool initialize() override;
    SubmitStatus submit(ExecutionRequest request,CompletionCallback callback) override;
    void shutdown() override;
    std::string backend_name() const override { return "NpuTimingBackend"; }
    bool is_preemptable() const override { return false; }
private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};
