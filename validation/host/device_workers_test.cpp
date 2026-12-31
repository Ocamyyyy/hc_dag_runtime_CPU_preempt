#include "device/eo_device_driver.h"
#include "runtime/cpu_topology.h"
#include <atomic>
#include <condition_variable>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>

namespace {
void check(bool value,const char* message) { if (!value) throw std::runtime_error(message); }
class ControlledSession final : public EoSession {
public:
    ControlledSession():EoSession("HOST_TEST_NO_HARDWARE",true) {}
    bool initialize() override { ++initializations;return true; }
    void shutdown() override { ++shutdowns; }
    bool shared_device() const override { return true; }
    bool supports_soft_model() const override { return true; }
    ExecutionResult execute(const ExecutionRequest& request) override {
        const int lane=request.target.node_type==NodeType::NPU?2:request.target.rp_id;
        std::unique_lock<std::mutex> lock(mutex);
        ++entered;condition.notify_all();condition.wait(lock,[&]{return released[lane];});
        ExecutionResult result;result.status=ExecutionStatus::SUCCEEDED;result.completed_frames=1;return result;
    }
    FpgaDriverResult configure(const ReconfigurationRequest&,const std::string&,uint64_t,const std::string&,const std::string&) override {
        std::unique_lock<std::mutex> lock(mutex);
        const auto sequence=++configurations;
        ++active_configurations;max_configurations=std::max(max_configurations,active_configurations);
        condition.notify_all();condition.wait(lock,[&]{return allowed_configurations>=sequence;});
        --active_configurations;
        FpgaDriverResult result;result.success=true;return result;
    }
    void wait(unsigned executions,unsigned configs) {
        std::unique_lock<std::mutex> lock(mutex);
        check(condition.wait_for(lock,std::chrono::seconds(5),[&]{return entered>=executions && configurations>=configs;}),"independent device workers did not enter");
    }
    void release(int lane) { std::lock_guard<std::mutex> lock(mutex);released[lane]=true;condition.notify_all(); }
    void allow(unsigned count) { std::lock_guard<std::mutex> lock(mutex);allowed_configurations=count;condition.notify_all(); }
    unsigned max_configurations{0};
    std::atomic<unsigned> initializations{0},shutdowns{0};
private:
    std::mutex mutex;std::condition_variable condition;
    std::array<bool,3> released{{false,false,false}};
    unsigned entered{0},configurations{0},active_configurations{0},allowed_configurations{0};
};
}
int main() {
    try {
        const auto cores=available_cpu_cores();check(cores.size()>=3,"three available host cores required");
        auto registry=std::make_shared<ExecutionRegistry>();
        for(int function:{1,2,330}) {
            check(registry->add_function({function,"worker.unit","unit",{},{},{}}),"function registration");
            check(registry->add_implementation({function,function==330?NodeType::NPU:NodeType::FPGA,"HOST_ONLY_CONTROLLED_SESSION",{},false,false,
                function==1?RpHandoffRole::FRAME_SOURCE:function==2?RpHandoffRole::INDEPENDENT_WRITER:RpHandoffRole::NONE}),"implementation");
            check(registry->add_capability({function==330?20:9+function,function==330?ResourceKind::STATIC_NPU:ResourceKind::DFX_RP,
                -1,function==330?-1:function-1,function,function==330?-1:100+function,"worker.unit",{}}),"capability");
        }
        check(registry->freeze(),"registry freeze");
        auto session=std::make_shared<ControlledSession>();EoMapping mapping;mapping.formal_shared_device=true;mapping.npu_resource=20;
        EoDeviceDriver driver(session,registry,mapping,cores[2],{{10,0,1,101,"unit0.bin",std::string(64,'a'),"FFT",1},
            {11,1,2,102,"unit1.bin",std::string(64,'b'),"ImageMake",1}});
        check(driver.initialize() && driver.initialize() && session->initializations==1,"exactly one physical-session initialization");
        std::atomic<unsigned> callbacks{0};std::atomic<bool> metadata{true};
        const auto callback=[&](FpgaDriverResult result) {
            if (!driver.is_callback_thread() || result.actual_cpu_core!=cores[2] ||
                result.timing.worker_start_us<result.timing.enqueued_us || result.timing.api_end_us<result.timing.api_start_us) metadata=false;
            ++callbacks;
        };
        for(int function:{1,2,330}) {
            ExecutionRequest request;request.request_id=function;request.job_id="unit";request.node_id=std::to_string(function);
            request.target={function==330?NodeType::NPU:NodeType::FPGA,function==330?20:9+function,-1,
                function==330?-1:function-1,function,function==330?-1:100+function};
            auto payload=std::make_shared<InvocationPayload>();payload->contract_version="unit";request.payload=payload;
            check(driver.execute_async(request,callback),"independent lane accepts");
            check(!driver.execute_async(request,callback),"duplicate rejected without callback");
        }
        session->wait(3,0);
        check(!driver.configure_async({10,10,0,1,101,0},callback),"same RP cannot CONFIG during execution");
        session->release(0);
        const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(callbacks.load()<1) { check(std::chrono::steady_clock::now()<deadline,"execution callback timeout");std::this_thread::yield(); }
        check(driver.configure_async({11,10,0,1,101,0},callback),"configuration lane accepts idle RP0");
        session->wait(3,1);session->release(1);
        while(callbacks.load()<2) { check(std::chrono::steady_clock::now()<deadline,"RP1 callback timeout");std::this_thread::yield(); }
        check(driver.configure_async({12,11,1,2,102,0},callback),"other RP CONFIG queued on unique Rec worker");
        auto shutdown=std::async(std::launch::async,[&]{driver.shutdown();});
        session->allow(1);session->wait(3,2);session->release(2);session->allow(2);
        check(shutdown.wait_for(std::chrono::seconds(5))==std::future_status::ready,"shutdown drains accepted operations");shutdown.get();
        driver.shutdown();
        check(callbacks==5 && metadata && session->shutdowns==1 && session->max_configurations==1,"callback exactly once, affinity, one Rec, one shutdown");
        check(!driver.configure_async({13,10,0,1,101,0},callback) && callbacks==5,"no late callbacks after shutdown");
        const auto statistics=driver.statistics();check(statistics.size()==4,"four device workers");
        for(const auto& lane:statistics)check(lane.actual_core==cores[2] && !lane.affinity_error && lane.accepted==lane.completed,"per-lane lifecycle and binding");
        auto unavailable=std::make_shared<ControlledSession>();
        EoDeviceDriver bad_binding(unavailable,registry,mapping,-1,{{10,0,1,101,"unit0.bin",std::string(64,'a'),"FFT",1}});
        check(!bad_binding.initialize() && unavailable->initializations==0,"bad affinity cannot initialize physical session");
        bad_binding.shutdown();check(unavailable->shutdowns==1,"startup failure cleanup is idempotent");
        auto phased_session=std::make_shared<ControlledSession>();mapping.rp_phase_handoff=true;
        EoDeviceDriver phased(phased_session,registry,mapping,cores[2],{{10,0,1,101,"unit0.bin",std::string(64,'a'),"FFT",1}});
        check(phased.initialize(),"phased worker startup");
        std::atomic<unsigned> phased_callbacks{0};
        const auto phase_callback=[&](FpgaDriverResult result){check(result.success,"phased completion");++phased_callbacks;};
        for(int function:{1,2,330}){
            ExecutionRequest request;request.request_id=100+function;request.job_id="phase";request.node_id=std::to_string(function);
            request.target={function==330?NodeType::NPU:NodeType::FPGA,function==330?20:9+function,-1,
                function==330?-1:function-1,function,function==330?-1:100+function};
            auto payload=std::make_shared<InvocationPayload>();payload->contract_version="unit";request.payload=payload;
            check(phased.execute_async(request,phase_callback)==(function!=330),"only compatible different-RP operations simultaneously in flight");
        }
        phased_session->wait(2,0);
        check(!phased.configure_async({1000,10,0,1,101,0},phase_callback),"CONFIG excluded for live phased operations");
        phased_session->release(0);phased_session->release(1);phased.shutdown();
        check(phased_callbacks==2&&phased_session->initializations==1&&phased_session->shutdowns==1,
            "phased accepted work drains once; rejected NPU and CONFIG have no callbacks");
        std::cout<<"DEVICE_WORKERS_PASS four CPU-bound lanes; independent fake calls only; real W3 global lock not removed\n";
        return 0;
    } catch(const std::exception& error) { std::cerr<<error.what()<<'\n';return 1; }
}
