#include "applications/eo.h"
#include "icraft-xir/utils/json.hpp"
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

extern "C" int sha256_fd(int,char[65]);
#if HC_PROBE_EO_NATIVE
extern "C" volatile std::sig_atomic_t interrupted;
#else
static volatile std::sig_atomic_t interrupted=0;
#endif
namespace {
using Json=nlohmann::json;
namespace fs=std::filesystem;
void require(bool valid,const std::string& message){if(!valid)throw std::runtime_error(message);}
void stop(int){interrupted=1;}
Json read_json(const fs::path& path){std::ifstream stream(path);require(bool(stream),"missing JSON: "+path.string());return Json::parse(stream);}
std::string hash(const fs::path& path){
    const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char result[65]{};
    require(descriptor>=0,"cannot open for SHA256: "+path.string());
    const int status=sha256_fd(descriptor,result);close(descriptor);require(!status,"SHA256 read failed");return result;
}
fs::path inside(const fs::path& root,const fs::path& path){
    const auto value=fs::weakly_canonical(root/path),relative=value.lexically_relative(root);
    require(!relative.empty()&&*relative.begin()!="..","path escapes deployment root");return value;
}
std::vector<uint8_t> fft_data(const fs::path& path){
    require(fs::file_size(path)==8192,"FFT vector must be 8192-byte signed-IQ16 2048 forward");
    std::ifstream stream(path,std::ios::binary);std::vector<uint8_t> data(8192);
    require(bool(stream.read(reinterpret_cast<char*>(data.data()),data.size())),"cannot read FFT vector");return data;
}
void save(const fs::path& path,const void* data,size_t bytes){
    std::ofstream stream(path,std::ios::binary|std::ios::out);require(bool(stream),"cannot create output");
    stream.write(static_cast<const char*>(data),bytes);stream.flush();require(bool(stream),"output write failed");
}
struct Options{
    fs::path root{"."},output{"runs/fft-npu-overlap"};
    std::string mode{"serial"},firmware{"/lib/firmware"};
    fs::path input{"data/radarsat1/fft_input.bin"},reference;
    bool run{false},inspect{false},acknowledge{false},device_ready{false};
    unsigned frames{8};
};
Options parse(int argc,char** argv){
    Options result;
    for(int index=1;index<argc;++index){const std::string option=argv[index];
        if(option=="--run")result.run=true;
        else if(option=="--inspect-only")result.inspect=true;
        else if(option=="--acknowledge-unverified-npu-fpga")result.acknowledge=true;
        else if(option=="--acknowledge-device-ready")result.device_ready=true;
        else{
            require(++index<argc,"missing option value");const std::string value=argv[index];
            if(option=="--root")result.root=value;
            else if(option=="--output")result.output=value;
            else if(option=="--mode")result.mode=value;
            else if(option=="--firmware-root")result.firmware=value;
            else if(option=="--fft-input")result.input=value;
            else if(option=="--fft-reference")result.reference=value;
            else if(option=="--frames"){
                require(!value.empty()&&value.find_first_not_of("0123456789")==std::string::npos,"frames must be an integer");
                const auto count=std::stoul(value);require(count>=1&&count<=32,"frames must be 1..32");result.frames=static_cast<unsigned>(count);
            }
            else throw std::runtime_error("unknown option: "+option);
        }
    }
    require(!(result.run&&result.inspect),"--run and --inspect-only conflict");
    require(result.mode=="serial"||result.mode=="overlap","mode must be serial or overlap");
    result.root=fs::canonical(result.root);result.output=fs::absolute(result.output);return result;
}
Json timing(const EoFftNpuProbeResult& value){
    const bool progress=eo_probe_dma_busy_progress(value);
    bool same_frame_progress=false;
    std::map<uint64_t,uint64_t> observed_layers;
    if(progress)for(const auto& sample:value.busy_samples){
        if((sample.at("status_before")|sample.at("status_after"))&(0x4770u|8u|0x1003u))continue;
        const auto frame=sample.at("frame_index"),layers=sample.at("layers");
        const auto previous=observed_layers.find(frame);
        if(previous!=observed_layers.end()&&previous->second<layers)same_frame_progress=true;
        observed_layers[frame]=layers;
    }
    uint64_t dma_sum=0,api_sum=0;
    for(const auto& frame:value.frames){
        const auto begin=frame.at("mm2s_begin_ns"),end=frame.at("dma_complete_ns");
        if(begin&&end>=begin)dma_sum+=end-begin;
        const auto api_begin=frame.at("api_begin_ns"),api_end=frame.at("api_end_ns");
        if(api_begin&&api_end>=api_begin)api_sum+=api_end-api_begin;
    }
    return {{"success",value.success},{"error",value.error},{"probe_triggered",value.triggered},
        {"validated_dma_envelopes_sum_ns",dma_sum},{"frame_api_sum_ns",api_sum},
        {"first_frame_pre_run_preparation_excluded_from_frame_api_sum",true},
        {"train_span_includes_preparation_and_drain_gaps",true},
        {"continuous_hardware_compute_overlap_proven",false},
        {"missed_window",value.missed_window},{"npu_run_store_ns",value.npu_run_ns},
        {"npu_first_full_layer_count_ns",value.npu_complete_ns},{"layer_before_ns",value.layer_before_ns},
        {"mm2s_submit_begin_ns",value.mm2s_begin_ns},{"s2mm_completion_observed_ns",value.dma_complete_ns},
        {"layer_after_ns",value.layer_after_ns},{"layers_before",value.layers_before},
        {"layers_after",value.layers_after},{"expected_layers",value.expected_layers},
        {"current_inference_instance_verified",value.current_instance_verified},{"timeline",value.timeline},
        {"failure_stage",value.failure_stage},
        {"requested_frames",value.requested_frames},{"completed_frames",value.completed_frames},{"frames",value.frames},
        {"dma_busy_progress_verified",value.dma_busy_progress_verified},{"dma_busy_samples",value.busy_samples},
        {"hardware_progress_across_fft_train",progress},
        {"hardware_progress_during_dma_fft_envelope",same_frame_progress},{"pure_fft_ip_overlap_proven",false},
        {"evidence_scope","CURRENT_EPOCH_LAYER_PROGRESS_ACROSS_REAL_DMA_TRAIN_WITH_BUSY_SAMPLES_NOT_CONTINUOUS_IP_OVERLAP"}};
}
}

int main(int argc,char** argv){
    Json report{{"schema","fft-npu-compute-probe-v1"},{"hardware_executed",false},{"passed",false},
        {"probe_variant","BOUNDED_MULTI_FRAME_CURRENT_EPOCH_V2"},
        {"preparation_boundary","BEFORE_RUN_BASE_NOT_BETWEEN_BASE_SIZE_RUN"},
        {"run_hook_position","AFTER_ACTUAL_RUN_STORE_BEFORE_WRITE32_RETURNS_TO_SDK"},
        {"dma_completion_timestamp_scope","AFTER_BOTH_DMA_WAIT_AND_LENGTH_VALIDATION_NOT_PURE_IP_END"},
        {"reverse_trigger_enabled",false},
        {"fft_numerical_validation","NOT_PERFORMED_USER_REQUESTED"},{"fft_numerical_acceptance",false},
        {"fft_reference_sha256",nullptr},
        {"pass_scope","DEVICE_COMPLETION_NPU_VALIDATION_AND_REQUESTED_OVERLAP_EVIDENCE"}};
    fs::path report_path;
    try{
        const auto options=parse(argc,argv);
        report["fft_frames"]=options.frames;
        report["generic_backend_parallelism_enabled"]=false;
        const auto inventory=read_json(inside(options.root,"config/hardware/formal_joint_try9.json"));
        require(inventory.at("hardware_profile")=="TRY9B-D-NATIVE-SIX-20261224"&&
                inventory.at("selection_confirmed")==true,"matching TRY9 shell inventory required");
        Json fft;
        for(const auto& entry:inventory.at("firmware"))if(entry.at("rm")=="FFT"&&entry.at("resource_id")==10&&entry.at("rp_id")==0)fft=entry;
        require(!fft.is_null()&&fft.at("configuration_id")==100,"explicit RP0 FFT binding required");
        const auto basename=fft.at("basename").get<std::string>();
        require(!basename.empty()&&basename!="."&&basename!=".."&&
            basename.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._-")==std::string::npos,"invalid registered firmware basename");
        std::vector<std::string> errors;
        const auto verify=[&](const fs::path& path,const Json& expected){
            const bool valid=fs::is_regular_file(path)&&!fs::is_symlink(path)&&fs::file_size(path)==expected.at("bytes").get<uint64_t>()&&hash(path)==expected.at("sha256");
            if(!valid)errors.push_back("missing/mismatched asset: "+path.string());
        };
        verify(fs::path(options.firmware)/basename,fft);
        const auto catalog=read_json(inside(options.root,"config/assets/local_assets.json"));
        for(const auto& entry:catalog.at("groups").at("eo").at("files"))verify(inside(options.root,entry.at("path").get<std::string>()),entry);
        const auto input=fft_data(inside(options.root,options.input));
        report["fft_input_sha256"]=hash(inside(options.root,options.input));
        report["fft_reference_option_ignored"]=!options.reference.empty();
        report["firmware"]=fft;report["mode"]=options.mode;
        for(const auto& entry:std::vector<std::pair<std::string,int>>{
            {"/dev/mem",R_OK|W_OK},{"/dev/udmabuf0",R_OK|W_OK},
            {"/sys/class/fpga_manager/fpga0/flags",R_OK},
            {"/sys/class/fpga_manager/fpga0/state",R_OK},{"/sys/class/fpga_manager/fpga0/firmware",W_OK}})
            if(access(entry.first.c_str(),entry.second))errors.push_back("device access: "+entry.first);
        std::ifstream flags("/sys/class/fpga_manager/fpga0/flags");std::string flag;flags>>flag;
        if(flag!="1"&&flag!="0x1"&&flag!="00000001")errors.push_back("user-prepared flags=1 required; no flag writes");
        std::ifstream state("/sys/class/fpga_manager/fpga0/state");std::string current_state;std::getline(state,current_state);
        report["fpga_manager_state"]=current_state;
        if(current_state!="operating")errors.push_back("FPGA Manager not operating");
        cpu_set_t available;CPU_ZERO(&available);
        if(sched_getaffinity(0,sizeof available,&available)||!CPU_ISSET(2,&available))errors.push_back("control CPU2 unavailable");
        if(!eo_sdk_available())errors.push_back("real AArch64 SDK not linked");
        report["errors"]=errors;report["ready_for_run"]=errors.empty();
        std::cout<<report.dump(2)<<std::endl;
        if(!options.run)return errors.empty()?0:2;
        require(errors.empty()&&options.acknowledge&&options.device_ready,
            "run requires successful inspection, --acknowledge-unverified-npu-fpga and --acknowledge-device-ready");
        cpu_set_t target;CPU_ZERO(&target);CPU_SET(2,&target);
        const int affinity=pthread_setaffinity_np(pthread_self(),sizeof target,&target);
        require(!affinity&&sched_getcpu()==2,"CPU2 binding failed, error="+std::to_string(affinity));
        require(!fs::exists(options.output),"output directory must be new; preserve previous logs/leases");
        fs::create_directories(options.output);report_path=options.output/"result.json";
        report["actual_control_core"]=sched_getcpu();report["hardware_executed"]=true;
        const auto initial_report=report.dump(2);save(report_path,initial_report.data(),initial_report.size());
        std::signal(SIGINT,stop);std::signal(SIGTERM,stop);
        EoSession session((options.output/"device").string(),true);
        require(session.configure_shared_device(options.firmware),"shared device preparation failed");
        fs::current_path(inside(options.root,"data/eo"));
        require(session.initialize(),"real shared Session initialization failed; preserve recovery lease");
        const auto configuration=session.configure({1,10,0,100,100,0},basename,fft.at("bytes"),fft.at("sha256"),"FFT");
        report["initial_configuration"]={{"success",configuration.success},{"error_code",configuration.error_code},
            {"error",configuration.error_message},{"start_us",configuration.start_time_us},{"end_us",configuration.end_time_us}};
        require(configuration.success,"initial real RP0 FFT CONFIG failed");
        std::vector<uint8_t> serial_fft(8192ull*options.frames),parallel_fft(8192ull*options.frames);
        const auto serial=session.fft_npu_probe(input,serial_fft,false,options.frames);
        report["serial"]=timing(serial);report["serial"]["fft_golden_bit_exact"]=nullptr;
        save(options.output/"serial_fft.bin",serial_fft.data(),serial_fft.size());
        report["serial"]["fft_output_sha256"]=hash(options.output/"serial_fft.bin");
        for(unsigned head=0;head<3;++head)save(options.output/("serial_head"+std::to_string(head)+".bin"),serial.heads[head].data(),serial.heads[head].size());
        require(serial.success,"serial hardware execution or NPU verification failed; no overlap attempted: "+serial.error);
        if(options.mode=="overlap"){
            require(!interrupted,"interrupted before overlap, no new request");
            const auto parallel=session.fft_npu_probe(input,parallel_fft,true,options.frames);
            report["overlap"]=timing(parallel);
            report["overlap"]["fft_golden_bit_exact"]=nullptr;
            report["overlap"]["npu_all_heads_serial_bit_exact"]=parallel.heads==serial.heads;
            save(options.output/"overlap_fft.bin",parallel_fft.data(),parallel_fft.size());
            report["overlap"]["fft_output_sha256"]=hash(options.output/"overlap_fft.bin");
            for(unsigned head=0;head<3;++head)save(options.output/("overlap_head"+std::to_string(head)+".bin"),parallel.heads[head].data(),parallel.heads[head].size());
            require(parallel.success&&parallel.heads==serial.heads,"overlap hardware execution or NPU numerical validation failed: "+parallel.error);
            require(report.at("overlap").at("hardware_progress_across_fft_train").get<bool>(),
                "INCONCLUSIVE: no current NPU progress witnessed across real FFT DMA train; not an overlap PASS");
        }
        session.shutdown();report["passed"]=true;
        const auto serialized=report.dump(2);save(report_path,serialized.data(),serialized.size());
        std::cout<<serialized<<'\n';return 0;
    }catch(const std::exception& error){
        report["passed"]=false;report["error"]=error.what();
        const auto serialized=report.dump(2);
        if(!report_path.empty()){try{save(report_path,serialized.data(),serialized.size());}catch(...) {}}
        std::cerr<<serialized<<'\n';return 2;
    }
}
