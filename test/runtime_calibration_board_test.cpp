#include "applications/csa.h"
#include "applications/eo.h"
#include "backend/fpga_backend.h"
#include "backend/npu_backend.h"
#include "device/eo_device_driver.h"
#include "runtime/cpu_topology.h"
#include "runtime/cpu_worker.h"
#include "icraft-xir/utils/json.hpp"
#include <algorithm>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <set>
#include <mutex>
#include <cerrno>
#include <sched.h>
#include <fcntl.h>
#include <unistd.h>

extern "C" int sha256_fd(int,char[65]);
namespace {
using Json=nlohmann::json;
using Payloads=std::unordered_map<std::string,std::shared_ptr<const ExecutionPayload>>;
namespace fs=std::filesystem;
volatile std::sig_atomic_t stopping=0;
void stop(int){stopping=1;}
int64_t now_us(){return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();}
void require(bool condition,const std::string& message){if(!condition)throw std::runtime_error(message);}
Json read_json(const fs::path& path){std::ifstream stream(path);require(bool(stream),"missing JSON: "+path.string());return Json::parse(stream);}
std::string digest(const fs::path& path){
    int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char value[65]{};
    require(descriptor>=0,"cannot open for SHA256: "+path.string());
    const auto status=sha256_fd(descriptor,value);close(descriptor);require(!status,"SHA256 read failed");return value;
}
std::string text(const fs::path& path){std::ifstream stream(path);std::string value;std::getline(stream,value);return value;}
fs::path inside(const fs::path& root,const fs::path& path){
    const auto resolved=fs::weakly_canonical(root/path),relative=resolved.lexically_relative(root);
    require(!relative.empty()&&*relative.begin()!="..","path escapes deployment root");return resolved;
}
struct Options {
    fs::path root{"."},plan{"config/calibration/try9_runtime.json"},output{"runs/calibration"},resume;
    std::string family{"all"},case_id,firmware{"/lib/firmware"};
    bool run{false},inspect{false},verify{false},experimental{false},acknowledge{false},recovered{false};
    bool resume_r2_m2_fix{false};
    bool resume_r3_config_fix{false};
};
Options parse(int argc,char** argv){
    Options result;
    for(int index=1;index<argc;++index){const std::string option=argv[index];
        if(option=="--run")result.run=true;
        else if(option=="--inspect-only")result.inspect=true;
        else if(option=="--verify-assets")result.verify=true;
        else if(option=="--experimental-npu-dpr")result.experimental=true;
        else if(option=="--acknowledge-unverified-dpr")result.acknowledge=true;
        else if(option=="--acknowledge-device-ready")result.recovered=true;
        else if(option=="--resume-r2-m2-fix")result.resume_r2_m2_fix=true;
        else if(option=="--resume-r3-config-fix")result.resume_r3_config_fix=true;
        else {require(++index<argc,"missing option value");const std::string value=argv[index];
            if(option=="--root")result.root=value;
            else if(option=="--plan")result.plan=value;
            else if(option=="--output")result.output=value;
            else if(option=="--family")result.family=value;
            else if(option=="--case")result.case_id=value;
            else if(option=="--firmware-root")result.firmware=value;
            else if(option=="--resume-from")result.resume=value;
            else throw std::runtime_error("unknown option: "+option);
        }
    }
    require(!(result.run&&result.inspect),"--run and --inspect-only are exclusive");
    require(result.family=="all"||result.family=="SAR"||result.family=="HardEO"||result.family=="SoftEO"||result.family=="CONFIG"||result.family=="MODEL","unknown family");
    require(result.resume.empty()||result.recovered,"resume requires --acknowledge-device-ready; no lease deletion or automatic recovery");
    require(!result.resume_r2_m2_fix||!result.resume.empty(),"--resume-r2-m2-fix requires --resume-from");
    require(!result.resume_r3_config_fix||!result.resume.empty(),"--resume-r3-config-fix requires --resume-from");
    result.root=fs::canonical(result.root);result.output=fs::absolute(result.output);
    if(!result.resume.empty())result.resume=fs::canonical(result.resume);
    return result;
}
struct Case {std::string id,family,node,source,target;int function{-1},resource{-1};};
std::vector<Case> enumerate(const Json& plan){
    require(plan.at("schema")=="runtime-calibration-plan-v1"&&plan.at("warmups")==1&&plan.at("measurements")==3,"expected 1 warmup and 3 measurements");
    std::vector<Case> result;std::set<std::string> unique;
    for(const std::string family:{"SAR","HardEO","SoftEO"})for(const auto& node:plan.at("families").at(family))
        for(int resource:node.at("resources")){
            const auto name=node.at("node").get<std::string>();
            result.push_back({family+":"+name+":r"+std::to_string(resource),family,name,"","",node.at("function_id"),resource});
        }
    for(auto domain=plan.at("configuration_domains").begin();domain!=plan.at("configuration_domains").end();++domain)
        for(const std::string source:domain.value())for(const std::string target:domain.value())
            result.push_back({"CONFIG:r"+domain.key()+":"+source+"->"+target,"CONFIG",source+"->"+target,source,target,-1,std::stoi(domain.key())});
    for(const auto& pair:plan.at("model_switches")){
        const auto source=pair.at(0).get<std::string>(),target=pair.at(1).get<std::string>();
        result.push_back({"MODEL:"+source+"->"+target,"MODEL",source+"->"+target,source,target,-1,20});
    }
    for(const auto& entry:result)require(unique.insert(entry.id).second,"duplicate calibration identity");
    require(result.size()==79,"calibration plan must cover 79 cases");return result;
}
std::vector<EoFirmwareBinding> firmware_bindings(const Json& inventory){
    require(inventory.at("selection_confirmed")==true&&inventory.at("hardware_profile")=="TRY9B-D-NATIVE-SIX-20261224","explicit matching TRY9 shell required");
    std::vector<EoFirmwareBinding> result;std::set<std::pair<int,std::string>> seen;
    const std::map<std::pair<int,std::string>,std::pair<int,std::vector<int>>> expected{
        {{10,"FFT"},{100,{100,120,140,160,2048}}},{{10,"NMS"},{101,{350,441}}},{{10,"Bypass"},{109,{9000}}},
        {{11,"M2"},{200,{110,130,150}}},{{11,"ImageMake"},{201,{310,410}}},{{11,"Bypass"},{209,{9001}}}};
    for(const auto& record:inventory.at("firmware")){
        const int resource=record.at("resource_id"),partition=record.at("rp_id"),configuration=record.at("configuration_id");
        const auto rm=record.at("rm").get<std::string>(),basename=record.at("basename").get<std::string>(),sha=record.at("sha256").get<std::string>();
        const auto found=expected.find({resource,rm});const auto bytes=record.at("bytes").get<uint64_t>();
        require(found!=expected.end()&&resource==10+partition&&configuration==found->second.first&&seen.insert({resource,rm}).second,"illegal RP/RM identity");
        require(!basename.empty()&&basename!="."&&basename!=".."&&basename.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")==std::string::npos&&
            sha.size()==64&&sha.find_first_not_of("0123456789abcdef")==std::string::npos&&bytes,"illegal firmware basename/hash/size");
        for(int function:found->second.second)result.push_back({resource,partition,function,configuration,basename,sha,rm,bytes});
    }
    require(seen.size()==6,"all six matching TRY9 partials including M2 are required");return result;
}
struct Samples {
    int descriptor{-1};std::ofstream csv;uint64_t count{0};
    const std::vector<std::string> fields{"case_id","phase","sample_id","status","request_id","node_id","resource_id","function_id","worker","target_core","actual_core",
        "submitted_us","start_us","end_us","callback_us","processor_service_us","worker_queue_wait_us","shared_resource_wait_us","device_api_us","reuse_check_us",
        "configuration_prepare_us","configuration_load_call_us","configuration_restore_us","model_select_us","model_initialization_us",
        "batch_begin","batch_end","stage","samples_per_frame","reference_manifest_sha256","origin_binary_sha256","origin_boot_id","inherited_sample",
        "error_code","error_message","completed_frames","buffers_quarantined"};
    explicit Samples(const fs::path& output):csv(output/"samples.csv"){
        descriptor=open((output/"samples.jsonl").c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC,0644);
        require(descriptor>=0&&bool(csv),"cannot create sample journal");
        for(size_t index=0;index<fields.size();++index)csv<<(index?",":"")<<fields[index];csv<<'\n';
    }
    ~Samples(){if(descriptor>=0)close(descriptor);}
    void append(Json value){
        value["journal_sequence"]=++count;const auto line=value.dump()+"\n";size_t offset=0;
        while(offset<line.size()){
            auto written=write(descriptor,line.data()+offset,line.size()-offset);
            if(written<0&&errno==EINTR)continue;
            require(written>0,"sample journal write failed; stop hardware admission");offset+=written;
        }
        require(!fsync(descriptor),"sample journal fsync failed");
        for(size_t index=0;index<fields.size();++index){
            if(index)csv<<',';const auto found=value.find(fields[index]);
            const std::string cell=found==value.end()?"":found->is_string()?found->get<std::string>():found->dump();
            csv<<'"';for(char character:cell){if(character=='"')csv<<'"';csv<<character;}csv<<'"';
        }
        csv<<'\n';csv.flush();require(bool(csv),"CSV write failed; JSONL retained");
        std::cout<<value.dump()<<std::endl;
    }
};
class Device {
public:
    const Options& options;std::shared_ptr<EoSession> session;std::shared_ptr<ExecutionRegistry> registry;
    std::shared_ptr<EoDeviceDriver> driver;std::shared_ptr<FpgaBackend> fpga;
    std::map<int,std::shared_ptr<ExecutionBackend>> backends;std::vector<EoFirmwareBinding> firmware;
    std::ofstream operations;std::mutex archive_mutex;uint64_t identity{0};
    void archive(const Json& record){std::lock_guard<std::mutex> lock(archive_mutex);operations<<record.dump()<<'\n';operations.flush();require(bool(operations),"device archive write failed");}
    Device(const Options& settings,std::shared_ptr<EoSession> owner,std::shared_ptr<ExecutionRegistry> functions,
           EoMapping mapping,std::vector<EoFirmwareBinding> bindings):options(settings),session(std::move(owner)),registry(std::move(functions)),firmware(std::move(bindings)){
        operations.open(options.output/"operations.jsonl");require(bool(operations),"cannot open device operation log");
        driver=std::make_shared<EoDeviceDriver>(session,registry,mapping,2,firmware);
        std::vector<RpCompatibilityEntry> compatible;for(const auto& entry:firmware)compatible.push_back({entry.resource_id,entry.rp_id,entry.function_id,entry.configuration_id});
        fpga=std::make_shared<FpgaBackend>(driver,compatible,[this](FpgaEvent event){
            archive(Json{{"domain",event.domain==FpgaOperationDomain::CONFIGURATION?"CONFIG":"EXECUTION"},
                {"event",static_cast<int>(event.type)},{"request_id",event.request_id},{"resource_id",event.resource_id},
                {"function_id",event.function_id},{"configuration_id",event.bitstream_id},{"start_us",event.start_time_us},{"end_us",event.end_time_us},{"error_code",event.error_code}});
        },FpgaBackendResourceMode::DYNAMIC_RECONFIGURABLE,registry);
        backends[10]=backends[11]=fpga;backends[20]=std::make_shared<NpuBackend>(driver,registry);
        for(int core:{0,1})backends[core]=std::make_shared<CpuBackend>(std::make_shared<CpuWorker>(core),registry,true);
    }
    ~Device(){for(auto& backend:backends)backend.second->shutdown();}
    template<class Result> Result await_configuration(std::future<Result>& future,uint64_t request_id){
        if(future.wait_for(std::chrono::seconds(60))==std::future_status::ready)return future.get();
        Json diagnostic{{"status","CONFIG_CALLBACK_TIMEOUT"},{"request_id",request_id},{"time_us",now_us()},
            {"hardware_state","UNKNOWN_RECOVERY_REQUIRED"},{"callbacks_fabricated",false},{"threads",Json::array()}};
        for(const auto& task:fs::directory_iterator("/proc/self/task")){
            Json thread{{"tid",task.path().filename().string()}};
            for(const std::string field:{"status","wchan","syscall"}){
                std::ifstream stream(task.path()/field);thread[field]=std::string(std::istreambuf_iterator<char>(stream),{});
            }
            diagnostic["threads"].push_back(std::move(thread));
        }
        const auto path=options.output/"configuration_timeout.json";
        {std::ofstream stream(path);stream<<diagnostic.dump(2)<<std::endl;}
        int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC);if(descriptor>=0){fsync(descriptor);close(descriptor);}
        std::cerr<<diagnostic.dump()<<"\nCONFIG hung: process stops without shutdown/reuse; cold system recovery required; leases retained"<<std::endl;
        std::_Exit(124);
    }
    void initialize(){for(auto& backend:backends)require(backend.second->initialize(),"Backend/Worker initialization failed");}
    const EoFirmwareBinding& binding(int resource,const std::string& rm)const{
        for(const auto& entry:firmware)if(entry.resource_id==resource&&entry.rm==rm)return entry;
        throw std::runtime_error("missing firmware binding");
    }
    Json configure(int resource,const std::string& rm,bool force=false){
        require(!stopping,"interrupted before CONFIG");const auto& target=binding(resource,rm);const auto state=fpga->get_rp_state(resource,resource-10);
        if(!force&&state&&state->state==RpState::READY&&state->current_bitstream_id==target.configuration_id){
            const auto start=now_us();const auto request_id=++identity;auto promise=std::make_shared<std::promise<FpgaDriverResult>>();auto future=promise->get_future();
            require(fpga->verify_residency_async({request_id,resource,resource-10,target.function_id,target.configuration_id,0},
                [promise](FpgaDriverResult result){promise->set_value(std::move(result));}),"residency verification rejected");
            const auto actual=await_configuration(future,request_id);const auto end=now_us();const auto checked=fpga->get_rp_state(resource,resource-10);
            const bool success=actual.success&&checked&&checked->state==RpState::READY&&checked->current_bitstream_id==target.configuration_id;
            Json sample=execution_timing_tags(actual.timing);
            for(auto& entry:sample.items())if(entry.key()!="shared_resource_domain")entry.value()=std::stoll(entry.value().get<std::string>());
            sample.update({{"status",success?"SUCCEEDED":"FAILED"},{"request_id",request_id},{"resource_id",resource},{"configuration_id",target.configuration_id},
                {"source_rm",rm},{"target_rm",rm},{"actual_dpr",false},{"reuse_check_us",actual.timing.api_end_us-actual.timing.api_start_us},
                {"worker","CONFIG_RESIDENCY_VERIFICATION_NO_REC_NO_DPR"},{"target_core",2},{"actual_core",actual.actual_cpu_core},
                {"start_us",actual.start_time_us},{"end_us",actual.end_time_us},{"callback_us",end},{"submitted_us",start},
                {"error_code",actual.error_code},{"error_message",actual.error_message}});
            archive(sample);return sample;
        }
        const uint64_t request_id=++identity;auto promise=std::make_shared<std::promise<ReconfigurationResult>>();auto future=promise->get_future();
        const auto submitted=now_us();const auto status=fpga->configure({request_id,resource,resource-10,target.function_id,target.configuration_id,0},
            [promise](ReconfigurationResult result){promise->set_value(std::move(result));});
        require(status==ReconfigurationSubmitStatus::ACCEPTED,"CONFIG rejected status="+std::to_string(static_cast<int>(status)));
        auto result=await_configuration(future,request_id);const auto callback=now_us();const auto actual=fpga->get_rp_state(resource,resource-10);
        require(result.configuration_request_id==request_id&&result.resource_id==resource&&result.bitstream_id==target.configuration_id,"CONFIG result identity mismatch");
        Json sample=execution_timing_tags(result.timing);
        for(auto& entry:sample.items())if(entry.key()!="shared_resource_domain")entry.value()=std::stoll(entry.value().get<std::string>());
        sample.update({{"status",result.status==ReconfigurationStatus::SUCCEEDED?"SUCCEEDED":"FAILED"},{"request_id",request_id},
            {"resource_id",resource},{"configuration_id",target.configuration_id},{"source_rm",state?Json(state->current_bitstream_id):Json(nullptr)},
            {"target_rm",rm},{"actual_dpr",true},{"reuse_check_us",-1},{"worker","CONFIG"},{"target_core",2},{"actual_core",result.driver_cpu_core},
            {"submitted_us",submitted},{"start_us",result.start_time_us},{"end_us",result.end_time_us},{"callback_us",callback},
            {"error_code",result.error_code},{"error_message",result.error_message}});
        if(result.status==ReconfigurationStatus::SUCCEEDED&&(!actual||actual->state!=RpState::READY||actual->current_bitstream_id!=target.configuration_id)){
            sample["status"]="FAILED";sample["error_message"]="CONFIG completed without READY matching RM";
        }
        archive(sample);return sample;
    }
    void ready(int resource,const std::string& rm){require(configure(resource,rm).at("status")=="SUCCEEDED","RM preparation failed; inspect operations.jsonl");}
    ExecutionResult execute(const std::string& node,int function,int resource,const std::shared_ptr<const ExecutionPayload>& payload,Json* sample=nullptr){
        require(!stopping,"interrupted before SUBMIT");ExecutionRequest request;request.request_id=++identity;request.job_id="serial-calibration";request.node_id=node;
        request.target={resource<2?NodeType::CPU:resource==20?NodeType::NPU:NodeType::FPGA,resource,resource<2?resource:-1,resource==10||resource==11?resource-10:-1,function,-1};
        if(resource==10||resource==11){
            const auto capability=registry->capabilities();const auto match=std::find_if(capability.begin(),capability.end(),[&](const ResourceCapability& value){return value.resource_id==resource&&value.function_id==function;});
            require(match!=capability.end(),"missing capability");request.target.configuration_id=match->configuration_id;
            const auto target=std::find_if(firmware.begin(),firmware.end(),[&](const auto& value){return value.resource_id==resource&&value.function_id==function;});
            require(target!=firmware.end(),"missing execution RM");ready(resource,target->rm);
        }
        request.payload=payload;auto promise=std::make_shared<std::promise<ExecutionResult>>();auto future=promise->get_future();
        const auto submitted=now_us();const auto accepted=backends.at(resource)->submit(request,[promise](ExecutionResult value){promise->set_value(std::move(value));});
        require(accepted==SubmitStatus::ACCEPTED,"SUBMIT rejected node="+node+" status="+std::to_string(static_cast<int>(accepted)));
        auto result=future.get();const auto callback=now_us();
        require(result.request_id==request.request_id&&result.node_id==node&&result.job_id==request.job_id&&result.actual_target.resource_id==resource,"completion identity mismatch");
        Json record=execution_timing_tags(result.timing);
        for(auto& entry:record.items())if(entry.key()!="shared_resource_domain")entry.value()=std::stoll(entry.value().get<std::string>());
        record.update({{"status",result.status==ExecutionStatus::SUCCEEDED?"SUCCEEDED":"FAILED"},{"request_id",result.request_id},{"node_id",node},
            {"function_id",function},{"resource_id",resource},{"worker",resource<2?"CPU"+std::to_string(resource):resource==20?"NPU":"RP"+std::to_string(resource-10)},
            {"target_core",resource<2?resource:2},{"actual_core",resource<2?result.actual_target.cpu_core:result.driver_cpu_core},
            {"submitted_us",submitted},{"start_us",result.start_time_us},{"end_us",result.end_time_us},{"callback_us",callback},
            {"processor_service_us",result.processor_service_us},{"completed_frames",result.completed_frames},{"error_code",result.error_code},
            {"error_message",result.error_message},{"buffers_quarantined",result.buffers_quarantined},{"model_initialization_us",resource==20?0:-1}});
        const auto invocation=std::dynamic_pointer_cast<const InvocationPayload>(payload);
        if(invocation){
            record["batch_begin"]=invocation->begin;record["batch_end"]=invocation->end;record["input_contract"]=invocation->contract_version;
            record["stage"]=invocation->parameters.count("stage")?invocation->parameters.at("stage"):-1;
            record["samples_per_frame"]=invocation->parameters.count("samples")?invocation->parameters.at("samples"):-1;
            record["input_buffers"]=Json::array();
            for(const auto& view:invocation->inputs)record["input_buffers"].push_back({{"buffer_id",view.buffer_id},{"format",view.format},
                {"offset",view.offset},{"bytes",view.length},{"immutable",view.storage->read_only()}});
            if(invocation->trace_tags.count("reference_manifest_sha256"))record["reference_manifest_sha256"]=invocation->trace_tags.at("reference_manifest_sha256");
        }
        archive(record);
        if(sample)*sample=std::move(record);return result;
    }
    void checked(const std::string& node,int function,int resource,const Payloads& payloads){
        require(execute(node,function,resource,payloads.at(node)).status==ExecutionStatus::SUCCEEDED,"input preparation failed at "+node+"; inspect operations.jsonl");
    }
    Json workers()const{
        Json result=Json::array();for(const auto& value:driver->statistics())result.push_back({{"worker",value.name},{"target_core",value.target_core},{"actual_core",value.actual_core},
            {"affinity_error",value.affinity_error},{"accepted",value.accepted},{"completed",value.completed}});return result;
    }
};
const std::vector<std::pair<std::string,int>> hard_steps{{"Prepare",300},{"ImageMake_0",310},{"ImageMake_1",310},{"Join",321},{"InputUpload",322},{"NPU",330},{"Decode",340},{"NMS",350}};
const std::vector<std::pair<std::string,int>> soft_steps{{"E0_PREPARE",400},{"E1_IMAGEMake",410},{"E2_NPU",420},{"E3_DECODE",430},{"E4_NMS",441},{"E5_RESULT",450}};
std::shared_ptr<BufferStorage> load_image(const fs::path& path){
    std::ifstream stream(path,std::ios::binary);require(bool(stream),"missing Soft image");
    auto result=std::make_shared<BufferStorage>(fs::file_size(path));stream.read(reinterpret_cast<char*>(result->bytes.data()),result->bytes.size());
    require(bool(stream),"Soft image read failed");result->validity=BufferValidity::VALID;return result;
}
std::map<std::string,std::vector<Json>> resume_cases(const fs::path& directory,const Json& identity,const Json& plan,bool allow_r2_m2_fix=false,bool allow_r3_config_fix=false){
    std::map<std::string,std::vector<Json>> result;
    if(directory.empty())return result;
    const auto previous=read_json(directory/"provenance.json");auto previous_identity=previous.at("identity");
    const bool changed_binary=previous_identity.at("binary_sha256")!=identity.at("binary_sha256");
    const bool audited_r3=allow_r3_config_fix&&previous_identity.at("binary_sha256")=="13ac50d9f44c6433a8f905fb256f28267adfb4edf142ef75e8d14b91f56deb59";
    if(changed_binary){
        require(audited_r3||(allow_r2_m2_fix&&previous_identity.at("binary_sha256")=="188626250dafa7616b1f69a869ca8691e8b130dbd5d1eb354bd6bc928195f2af"),
            "different binary requires audited --resume-r2-m2-fix for the original r2 binary only");
        previous_identity["binary_sha256"]=identity.at("binary_sha256");
    }
    require(previous_identity==identity,"resume provenance differs (plan/hardware/assets)");
    const std::set<std::string> unchanged_r2_cases{"SAR:S2_0:r0","SAR:S2_0:r1","SAR:S2_0:r10","SAR:S3_0:r0","SAR:S3_0:r1"};
    require(fs::file_size(directory/"samples.jsonl")<=8388608,"resume journal exceeds bounded 79-case capacity");
    std::map<std::string,Case> expected;for(const auto& entry:enumerate(plan))expected.emplace(entry.id,entry);
    std::ifstream journal(directory/"samples.jsonl");require(bool(journal),"missing previous journal");
    std::set<std::tuple<std::string,std::string,std::string>> seen;
    std::map<std::string,std::vector<Json>> groups;std::string line;
    while(std::getline(journal,line)){
        require(!line.empty()&&line.size()<=65536,"empty/oversized/truncated journal record");const auto value=Json::parse(line);
        const auto name=value.at("case_id").get<std::string>(),phase=value.at("phase").get<std::string>(),sample=value.at("sample_id").get<std::string>();
        require(expected.count(name)&&(phase=="warmup"||phase=="measurement")&&!sample.empty()&&
            (value.at("status")=="SUCCEEDED"||value.at("status")=="FAILED")&&seen.emplace(name,phase,sample).second,"invalid/duplicate resume sample identity");
        groups[name].push_back(value);
    }
    for(const auto& group:groups){unsigned warmups=0,measurements=0;bool failed=false;
        const auto& entry=expected.at(group.first);
        const std::string metric=entry.resource<2?"processor_service_us":entry.family=="CONFIG"&&entry.source==entry.target?"reuse_check_us":"device_api_us";
        for(const auto& value:group.second){
            if(value.at("status")!="SUCCEEDED"){failed=true;continue;}
            require(value.contains(metric)&&value.at(metric).is_number_integer()&&value.at(metric).get<int64_t>()>=0,"invalid resume timing");
            if(value.at("phase")=="warmup")++warmups;else ++measurements;
        }
        if(!failed&&warmups==1&&measurements==3&&(!changed_binary||
            (audited_r3&&entry.family!="CONFIG"&&entry.family!="MODEL")||(!audited_r3&&unchanged_r2_cases.count(group.first)))){
            auto inherited=group.second;
            for(auto& value:inherited){
                if(changed_binary&&!audited_r3)require(value.at("completed_frames")==750&&value.at("batch_begin")==0&&value.at("batch_end")==750&&
                    value.at("samples_per_frame")==2048&&value.at("resource_id")==entry.resource&&value.at("function_id")==entry.function&&
                    value.at("actual_core")==(entry.resource<2?entry.resource:2),"r2 preserved sample workload/Worker identity mismatch");
                if(!value.contains("origin_binary_sha256"))value["origin_binary_sha256"]=previous.at("identity").at("binary_sha256");
                if(!value.contains("origin_boot_id"))value["origin_boot_id"]=previous.value("boot_id",std::string("unknown"));
                value["inherited_sample"]=true;
            }
            result.emplace(group.first,std::move(inherited));
        }
    }
    return result;
}
Json run(const Options& options,const Json& plan,const std::vector<Case>& cases,std::shared_ptr<EoSession> session,
         std::shared_ptr<ExecutionRegistry> registry,EoMapping mapping,const std::vector<EoFirmwareBinding>& firmware,const Json& provenance){
    require(!fs::exists(options.output),"output must be new; preserve prior samples/leases");fs::create_directories(options.output);
    std::ofstream(options.output/"provenance.json")<<provenance.dump(2)<<'\n';
    std::signal(SIGINT,stop);std::signal(SIGTERM,stop);Samples samples(options.output);std::set<std::string> completed;
    for(const auto& group:resume_cases(options.resume,provenance.at("identity"),plan,options.resume_r2_m2_fix,options.resume_r3_config_fix)){
        completed.insert(group.first);for(const auto& value:group.second)samples.append(value);
    }
    fs::current_path(inside(options.root,"data/eo"));
    const auto binding=bind_current_thread(2);require(!binding.error&&sched_getcpu()==2,"control CPU2 affinity failed");
    Device device(options,session,registry,mapping,firmware);device.initialize();
    device.ready(10,"Bypass");device.ready(11,"Bypass");
    std::ofstream(options.output/"initialization.json")<<Json{{"device_sessions",1},{"sessions_initialized_once",true},{"flags_written",false},
        {"initial_rps","BYPASS_CONFIRMED_BY_SUCCESSFUL_REAL_CONFIG_AND_READY"},{"workers",device.workers()},{"init_end_us",now_us()}}.dump(2)<<'\n';
    Payloads sar;std::shared_ptr<SarReferenceData> references;std::shared_ptr<BufferStorage> image;unsigned context_id=0;
    std::vector<std::string> failed_cases;bool failed=false;
    for(const auto& entry:cases){
        if(completed.count(entry.id)||stopping)continue;
        Payloads payloads,model_hard,model_soft;const int cpu=entry.resource<2?entry.resource:0;bool failure_journaled=false;
        try{
            if(entry.family=="SAR"){
                if(!references){references=SarReferenceData::load(inside(options.root,"config/applications/csa/references/manifest.json").string(),inside(options.root,"data").string());
                    sar=bind_sar_payloads(inside(options.root,"data/sar").string(),(options.output/"sar_actual_outputs").string(),false,SarDataMode::ReferenceReplay,references);
                    std::ofstream(options.output/"sar_preload.json")<<Json{{"before_first_SAR_measurement",true},{"preload_us",references->preload_us},
                        {"loaded_bytes",references->loaded_bytes},{"reference_manifest_sha256",references->manifest_sha256}}.dump(2)<<'\n';}
                auto invocation=std::make_shared<InvocationPayload>(*std::dynamic_pointer_cast<const InvocationPayload>(sar.at(entry.node)));
                invocation->lifetime_dependencies.clear();invocation->trace_tags["execution_scope"]="INDEPENDENT_NODE_CALIBRATION_REFERENCE_INPUT_NOT_DAG_COMPLETION";
                payloads[entry.node]=invocation;
            }else if(entry.family=="HardEO"){
                payloads=bind_eo_private_payloads(0,(options.output/("hard_cpu_"+std::to_string(++context_id))).string());
                for(const auto& step:hard_steps){if(step.first==entry.node)break;
                    if(entry.node=="NPU"&&step.first=="InputUpload")break;
                    device.checked(step.first,step.second,step.second==322||step.second==330?20:cpu,payloads);}
            }else if(entry.family=="SoftEO"){
                if(!image)image=load_image(inside(options.root,"data/eo/soft/input.jpg"));payloads=bind_soft_eo_formal_payloads(image);
                for(const auto& step:soft_steps){if(step.first==entry.node)break;device.checked(step.first,step.second,step.second==420?20:cpu,payloads);}
            }else if(entry.family=="MODEL"){
                model_hard=bind_eo_private_payloads(0,(options.output/("model_cpu_"+std::to_string(++context_id))).string());
                for(const auto& step:hard_steps){if(step.second==322)break;device.checked(step.first,step.second,0,model_hard);}
                if(!image)image=load_image(inside(options.root,"data/eo/soft/input.jpg"));model_soft=bind_soft_eo_formal_payloads(image);
                device.checked("E0_PREPARE",400,0,model_soft);device.checked("E1_IMAGEMake",410,0,model_soft);
            }
            const auto model=[&](const std::string& name,Json* sample){
                if(name=="soft352")return device.execute("E2_NPU",420,20,model_soft.at("E2_NPU"),sample);
                Json upload;auto first=device.execute("InputUpload",322,20,model_hard.at("InputUpload"),&upload);
                if(first.status!=ExecutionStatus::SUCCEEDED){if(sample)*sample=upload;return first;}
                auto result=device.execute("NPU",330,20,model_hard.at("NPU"),sample);
                if(sample){(*sample)["device_api_us"]=sample->at("device_api_us").get<int64_t>()+upload.at("device_api_us").get<int64_t>();
                    for(const std::string field:{"worker_queue_wait_us","shared_resource_wait_us"})
                        (*sample)[field]=sample->at(field).get<int64_t>()+upload.at(field).get<int64_t>();
                    (*sample)["model_select_us"]=upload.at("model_select_us");(*sample)["submitted_us"]=upload.at("submitted_us");
                    (*sample)["start_us"]=upload.at("start_us");(*sample)["upload_request_id"]=upload.at("request_id");}
                return result;
            };
            for(unsigned index=0;index<4&&!stopping;++index){
                Json sample;const auto submitted=now_us();
                try{
                    if(entry.family=="CONFIG"){
                        device.ready(entry.resource,entry.source);
                        const auto source=device.fpga->get_rp_state(entry.resource,entry.resource-10);
                        require(source&&source->state==RpState::READY&&source->current_bitstream_id==device.binding(entry.resource,entry.source).configuration_id,"source RM identity mismatch");
                        sample=device.configure(entry.resource,entry.target,entry.source!=entry.target);
                        sample["source_rm"]=entry.source;sample["target_rm"]=entry.target;
                    }else if(entry.family=="MODEL"){
                        require(model(entry.source,nullptr).status==ExecutionStatus::SUCCEEDED,"source model execution failed");
                        model(entry.target,&sample);sample["source_model"]=entry.source;sample["target_model"]=entry.target;
                        sample["metric_scope"]="target complete upload+inference+output APIs; source invocation excluded; persistent dual Session";
                    }else{
                        if(entry.family=="HardEO"&&entry.node=="NPU")device.checked("InputUpload",322,20,payloads);
                        device.execute(entry.node,entry.function,entry.resource,payloads.at(entry.node),&sample);
                    }
                    sample.update({{"case_id",entry.id},{"phase",index?"measurement":"warmup"},{"sample_id",std::to_string(index)},
                        {"origin_binary_sha256",provenance.at("identity").at("binary_sha256")},{"origin_boot_id",provenance.at("boot_id")},{"inherited_sample",false},
                        {"sar_mode",entry.family=="SAR"?"ReferenceReplay":"not_applicable"},{"source_of_inputs","verified_preloaded_SAR_or_actual_Backend_prerequisites"}});
                    samples.append(sample);
                    require(sample.at("status")=="SUCCEEDED","measured operation failed");
                    if(entry.family=="HardEO"&&entry.node=="InputUpload")device.checked("NPU",330,20,payloads);
                }catch(const std::exception& error){
                    if(sample.empty()||sample.at("status")=="SUCCEEDED")samples.append({{"case_id",entry.id},{"phase",index?"measurement":"warmup"},
                        {"sample_id",sample.empty()?std::to_string(index):"cleanup-"+std::to_string(index)},
                        {"status","FAILED"},{"error_message",error.what()},{"submitted_us",submitted},{"end_us",now_us()}});
                    failure_journaled=true;
                    throw;
                }
            }
            if(!stopping)completed.insert(entry.id);
        }catch(const std::exception& error){
            failed=true;failed_cases.push_back(entry.id);
            if(!failure_journaled)samples.append({{"case_id",entry.id},{"phase","warmup"},{"sample_id","preparation"},
                {"status","FAILED"},{"error_message",error.what()},{"end_us",now_us()}});
            Json record{{"case_id",entry.id},{"status","FAILED"},{"error",error.what()},{"no_automatic_retry",true},{"time_us",now_us()}};
            std::ofstream(options.output/"failure.json")<<record.dump(2)<<'\n';std::cerr<<record.dump()<<'\n';break;
        }
    }
    Json report{{"schema","runtime-calibration-execution-v1"},{"selected_cases",cases.size()},{"completed_cases",completed},{"failed_cases",failed_cases},
        {"stopped",bool(stopping)},{"success",!failed&&!stopping&&completed.size()>=cases.size()},
        {"workers",device.workers()},{"w3_protection","PRESERVED_GLOBAL_SESSION_LOCK"},{"serial_execution",true},
        {"hardware_numerical_acceptance",false},{"wcet_certified",false},{"internal_unmeasurable_components","-1; no invented pure IP timing"}};
    std::ofstream(options.output/"execution_report.json")<<report.dump(2)<<'\n';return report;
}
}
int main(int argc,char** argv){
    try{
        const auto options=parse(argc,argv);const auto plan_path=inside(options.root,options.plan);const auto plan=read_json(plan_path);
        auto all=enumerate(plan);std::vector<Case> selected;
        for(const auto& entry:all)if((options.family=="all"||options.family==entry.family)&&(options.case_id.empty()||entry.id==options.case_id))selected.push_back(entry);
        require(!selected.empty(),"no selected cases");
        const auto hardware_path=inside(options.root,"config/hardware/formal_joint_try9.json");const auto hardware=read_json(hardware_path);
        const auto firmware=firmware_bindings(hardware);EoMapping mapping;mapping.formal_shared_device=true;mapping.cpu_cores={0,1};mapping.image_resource=11;mapping.nms_resource=10;mapping.npu_resource=20;
        auto registry=std::make_shared<ExecutionRegistry>();auto session=std::make_shared<EoSession>((options.output/"device").string(),options.experimental);
        require(session->configure_soft_model(inside(options.root,"data/eo/soft/assets/YoloV5_s_352x640_8_BY.json").string(),inside(options.root,"data/eo/soft/assets/YoloV5_s_352x640_8_BY.raw").string()),"configure dual model paths");
        require(register_csa_cpu_functions(*registry,0,0)&&register_csa_cpu_resource(*registry,1,1)&&
            register_csa_fpga_functions(*registry,10,"eo.shared-session-dma-cdma-npu",0,100)&&
            register_csa_fpga_functions(*registry,11,"eo.shared-session-dma-cdma-npu",1,200)&&
            register_eo_functions(*registry,mapping,session)&&register_soft_eo_cpu_functions(*registry,mapping),"application Registry construction failed");
        if(eo_sdk_available())require(register_soft_eo_npu_function(*registry,mapping,session),"NPU/FPGA Registry construction failed");
        require(registry->freeze(),"Registry freeze failed");
        Json report{{"schema","runtime-calibration-inspection-v1"},{"expected_cases",all.size()},{"selected_cases",selected.size()},
            {"warmups",1},{"measurements",3},{"sdk_linked",eo_sdk_available()},{"hardware_executed",false},{"periodic_scheduler_started",false},
            {"w3_lock_retained",true},{"hardware_profile",plan.at("hardware_profile")},{"cases",Json::array()},{"firmware",Json::array()}};
        std::vector<std::string> errors;const auto capabilities=registry->capabilities();
        for(const auto& entry:all){
            bool binding=entry.family=="CONFIG"||entry.family=="MODEL";
            for(const auto& capability:capabilities)if(capability.resource_id==entry.resource&&capability.function_id==entry.function&&
                registry->implementation(entry.function,entry.resource<2?NodeType::CPU:entry.resource==20?NodeType::NPU:NodeType::FPGA))binding=true;
            report["cases"].push_back({{"case_id",entry.id},{"function_id",entry.function},{"resource_id",entry.resource},{"registered",binding}});
            if(!binding)errors.push_back("missing real binding: "+entry.id);
        }
        std::set<std::string> inspected;
        for(const auto& entry:firmware){if(!inspected.insert(entry.basename).second)continue;
            const fs::path path=fs::path(options.firmware)/entry.basename;
            const bool size=fs::is_regular_file(path)&&!fs::is_symlink(path)&&fs::file_size(path)==entry.bytes;
            const bool matched=size&&(options.verify||options.run)&&digest(path)==entry.sha256;
            report["firmware"].push_back({{"basename",entry.basename},{"bytes",entry.bytes},{"sha256",entry.sha256},{"size_matches",size},{"sha256_matches",matched}});
            if(!size||((options.verify||options.run)&&!matched))errors.push_back("firmware missing/mismatched: "+entry.basename);
        }
        Json asset_identity=Json::array();const auto catalog=read_json(inside(options.root,"config/assets/local_assets.json"));
        for(const std::string group:{"sar","sar-reference","eo","eo-soft"})for(const auto& asset:catalog.at("groups").at(group).at("files")){
            const auto path=inside(options.root,asset.at("path").get<std::string>());
            const bool size=fs::is_regular_file(path)&&!fs::is_symlink(path)&&fs::file_size(path)==asset.at("bytes").get<uint64_t>();
            bool matched=size;if(size&&(options.verify||options.run))matched=digest(path)==asset.at("sha256");
            if(!matched)errors.push_back("asset missing/mismatched: "+path.string());asset_identity.push_back(asset);
        }
        const auto flags=text("/sys/class/fpga_manager/fpga0/flags");
        report["manager_state"]=text("/sys/class/fpga_manager/fpga0/state");report["flags"]=flags;
        if(report["manager_state"]!="operating")errors.push_back("FPGA Manager must report operating before initialization");
        if(flags!="1"&&flags!="0x1"&&flags!="00000001")errors.push_back("user must prepare flags=1 before process startup");
        if(access("/sys/class/fpga_manager/fpga0/firmware",W_OK)||access("/sys/class/fpga_manager/fpga0/state",R_OK))errors.push_back("FPGA Manager access unavailable");
        const auto cores=available_cpu_cores();for(int core:{0,1,2,3})if(std::find(cores.begin(),cores.end(),core)==cores.end())errors.push_back("CPU affinity unavailable: "+std::to_string(core));
        if(!eo_sdk_available())errors.push_back("real localized AArch64 SDK required");
        if(access((fs::canonical("/proc/self/exe").parent_path()/"fpga_manager_loader").c_str(),X_OK))errors.push_back("missing executable sibling fpga_manager_loader");
        if(!options.experimental||!options.acknowledge)errors.push_back("--experimental-npu-dpr --acknowledge-unverified-dpr required; not a safety certificate");
        Json identity{{"binary_sha256",digest(fs::canonical("/proc/self/exe"))},{"plan_sha256",digest(plan_path)},
            {"hardware_sha256",digest(hardware_path)},{"assets",asset_identity}};
        report["identity"]=identity;report["resume_complete_cases"]=Json::array();
        report["resume_r2_m2_fix"]=options.resume_r2_m2_fix;
        report["resume_r3_config_fix"]=options.resume_r3_config_fix;
        for(const auto& group:resume_cases(options.resume,identity,plan,options.resume_r2_m2_fix,options.resume_r3_config_fix))report["resume_complete_cases"].push_back(group.first);
        report["errors"]=errors;report["ready_for_run"]=errors.empty();std::cout<<report.dump(2)<<std::endl;
        if(!options.run)return 0;
        require(errors.empty(),"preflight failed; no hardware initialized");
        require(session->configure_shared_device(options.firmware),"shared hardware path preparation failed");
        Json provenance{{"identity",identity},{"boot_id",text("/proc/sys/kernel/random/boot_id")},
            {"start_monotonic_us",now_us()},{"resume_from",options.resume.string()},{"sar_mode","ReferenceReplay"},{"selected_family",options.family},
            {"resume_r2_m2_fix",options.resume_r2_m2_fix},
            {"source_of_hardware_compatibility","USER_CONFIRMED_MATCHING_TRY9_SHELL_AND_SIX_HASHED_PARTIALS"}};
        const auto report_run=run(options,plan,selected,session,registry,mapping,firmware,provenance);
        std::cout<<report_run.dump(2)<<std::endl;return report_run.at("success")==true?0:1;
    }catch(const std::exception& error){std::cerr<<"CALIBRATION_FAILED: "<<error.what()<<'\n';return 1;}
}
