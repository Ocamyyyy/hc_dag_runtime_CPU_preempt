#include "applications/eo.h"
#include "icraft-xir/utils/json.hpp"
extern "C" {
#include "nms.h"
int sha256_fd(int,char[65]);
}
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#if HC_PROBE_EO_NATIVE
extern "C" volatile std::sig_atomic_t interrupted;
#else
static volatile std::sig_atomic_t interrupted=0;
#endif
namespace {
using Json=nlohmann::json;
namespace fs=std::filesystem;
void require(bool condition,const std::string& message){if(!condition)throw std::runtime_error(message);}
void stop(int){interrupted=1;}
Json read_json(const fs::path& path){std::ifstream stream(path);require(bool(stream),"missing JSON: "+path.string());return Json::parse(stream);}
fs::path inside(const fs::path& root,const fs::path& relative){
    const auto path=fs::weakly_canonical(root/relative),difference=path.lexically_relative(root);
    require(!difference.empty()&&*difference.begin()!="..","asset escapes deployment root");return path;
}
std::string hash(const fs::path& path){
    const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char value[65]{};
    require(descriptor>=0,"cannot open asset: "+path.string());
    const int status=sha256_fd(descriptor,value);close(descriptor);require(!status,"asset SHA failed");return value;
}
std::vector<uint8_t> read_bytes(const fs::path& path){
    std::ifstream stream(path,std::ios::binary);std::vector<uint8_t> value(fs::file_size(path));
    require(bool(stream.read(reinterpret_cast<char*>(value.data()),value.size())),"asset read failed");return value;
}
void save(const fs::path& path,const std::vector<uint8_t>& bytes){
    std::ofstream stream(path,std::ios::binary);stream.write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    stream.flush();require(bool(stream),"output archive failed");
}
Json observation(const EoDualRpProbeResult& result){
    return Json{{"hardware_success",result.success},{"phase",result.phase},{"generation",result.generation},{"timeline",result.timeline},
        {"writer_final",result.writer},{"writer_at_input_delivery",result.writer_at_delivery},{"error",result.error},
        {"s2mm_status_at_park",result.rx_status_at_park},{"s2mm_status_before_restore",result.rx_status_before_restore},
        {"s2mm_complete_observed_at_park",result.timeline.count("guard2_confirm_ns")&&result.timeline.at("guard2_confirm_ns")?
            Json((result.rx_status_at_park&0x1002u)==0x1002u):Json(nullptr)},
        {"arithmetic_overlap_proven",false},{"writer_last_b_timestamp_scope","HOST_OBSERVATION_AFTER_COUNTER_VALIDATION_NOT_PHYSICAL_BUS_TIMESTAMP"}};
}
struct Options{
    fs::path root{"."},output{"runs/dual-rp-handoff"},stage_a,fft_input,fft_reference;
    std::string stage{"nms"},firmware{"/lib/firmware"},input_sha,reference_sha;
    unsigned boxes{4096};int fft_mode{1};
    bool run{false},inspect{false},ack{false};
};
Options parse(int argc,char** argv){
    Options result;
    for(int index=1;index<argc;index++){
        const std::string option=argv[index];
        if(option=="--run")result.run=true;
        else if(option=="--inspect-only")result.inspect=true;
        else if(option=="--acknowledge-fixed-config-and-candidate-protocol")result.ack=true;
        else{
            require(++index<argc,"missing argument value");const std::string value=argv[index];
            if(option=="--root")result.root=value;
            else if(option=="--output")result.output=value;
            else if(option=="--stage")result.stage=value;
            else if(option=="--firmware-root")result.firmware=value;
            else if(option=="--stage-a-result")result.stage_a=value;
            else if(option=="--fft-input")result.fft_input=value;
            else if(option=="--fft-reference")result.fft_reference=value;
            else if(option=="--fft-input-sha256")result.input_sha=value;
            else if(option=="--fft-reference-sha256")result.reference_sha=value;
            else if(option=="--boxes"||option=="--fft-mode"){
                require(!value.empty()&&value.find_first_not_of("0123456789")==std::string::npos,"integer argument required");
                const auto number=std::stoul(value);
                if(option=="--boxes"){require(number>0&&number<=8192,"boxes must be 1..8192");result.boxes=number;}
                else{require(number<=3,"FFT mode must be 0..3");result.fft_mode=number;}
            }else throw std::runtime_error("unknown option: "+option);
        }
    }
    require(!(result.run&&result.inspect),"--run conflicts with --inspect-only");
    require(result.stage=="nms"||result.stage=="fft","stage must be nms or fft");
    result.root=fs::canonical(result.root);result.output=fs::absolute(result.output);
    return result;
}
}
int main(int argc,char** argv){
    Json report{{"schema","try9-dual-rp-handoff-result-v1"},{"hardware_executed",false},{"passed",false},
        {"handoff_verified",false},{"arithmetic_overlap_proven",false},{"npu_sessions_created",0},{"dpr_count",0},
        {"scope","FIXED_RM_SERIAL_BASELINE_THEN_CANDIDATE_PHASE_HANDOFF_NOT_RUNTIME_OR_RTA_ACCEPTANCE"}};
    fs::path report_path;
    const auto persist=[&]{if(!report_path.empty()){std::ofstream stream(report_path);stream<<report.dump(2)<<'\n';stream.flush();require(bool(stream),"result JSON write failed");}};
    try{
        const auto options=parse(argc,argv);std::vector<std::string> errors;
        const auto contract=read_json(inside(options.root,"config/hardware/dual_rp_handoff.json"));
        report["stage"]=options.stage;report["hardware_profile"]=contract.at("hardware_profile");
        if(options.stage=="fft")require(!options.stage_a.empty(),"FFT stage requires prior successful --stage-a-result");
        for(const auto& source:contract.at("sources"))require(hash(inside(options.root,source.at("path").get<std::string>()))==source.at("sha256"),"candidate evidence SHA differs");
        report["candidate_protocol_sha256"]=contract.at("sources").at(1).at("sha256");
        const auto inventory=read_json(inside(options.root,"config/hardware/formal_joint_try9.json"));
        require(inventory.at("hardware_profile")==report["hardware_profile"],"TRY9 profile differs");
        for(const auto& entry:inventory.at("firmware"))if(entry.at("rm")=="ImageMake"||entry.at("rm")== (options.stage=="nms"?"NMS":"FFT")){
            const auto path=fs::path(options.firmware)/entry.at("basename").get<std::string>();
            if(!fs::is_regular_file(path)||fs::is_symlink(path)||fs::file_size(path)!=entry.at("bytes")||hash(path)!=entry.at("sha256"))errors.push_back("missing/mismatched firmware identity: "+path.string());
        }
        const auto references=read_json(inside(options.root,"config/applications/eo_reference.json"));
        const auto catalog=read_json(inside(options.root,"config/assets/local_assets.json"));
        std::vector<std::string> bootstrap={"data/eo/imagemake/data/oracle.json"};
        for(unsigned image_index=1;image_index<=2;image_index++){
            const auto name="data/eo/test"+std::to_string(image_index);
            bootstrap.push_back(name+(image_index==1?".png":".jpg"));
            for(unsigned head=0;head<3;head++)bootstrap.push_back(name+"."+std::to_string(head)+".f32");
            bootstrap.push_back("data/eo/imagemake/data/test"+std::to_string(image_index)+".rgb");
            bootstrap.push_back("data/eo/imagemake/data/test"+std::to_string(image_index)+".host-cast.c4");
        }
        for(const auto& required:bootstrap){
            bool verified=false;
            for(const auto& group:catalog.at("groups"))for(const auto& entry:group.at("files"))if(entry.at("path")==required){
                const auto path=inside(options.root,required);verified=fs::file_size(path)==entry.at("bytes")&&hash(path)==entry.at("sha256");
            }
            require(verified,"native FPGA-only initialization asset missing/mismatched: "+required);
        }
        for(const auto& name:{"hard_rgb","hard_tensor"}){
            const auto& entry=references.at("assets").at(name);const auto path=inside(options.root,entry.at("path").get<std::string>());
            require(fs::file_size(path)==entry.at("bytes")&&hash(path)==entry.at("sha256"),"ImageMake reference identity differs");
        }
        if(options.stage=="fft"){
            require(!options.stage_a.empty(),"FFT stage requires prior successful --stage-a-result");
            const auto previous=read_json(fs::absolute(options.stage_a));
            require(previous.at("passed")==true&&previous.at("stage")=="nms"&&previous.at("handoff_verified")==true&&
                previous.at("hardware_profile")==report["hardware_profile"]&&previous.at("candidate_protocol_sha256")==report["candidate_protocol_sha256"],"stage A result is not a matching successful handoff");
            const auto& defaults=contract.at("default_fft");
            require(options.fft_mode==1||(!options.fft_input.empty()&&!options.fft_reference.empty()&&!options.input_sha.empty()&&!options.reference_sha.empty()),"nondefault FFT/IFFT mode requires explicit input/reference/SHA");
            const auto source=inside(options.root,options.fft_input.empty()?fs::path(defaults.at("input").at("path").get<std::string>()):options.fft_input);
            const auto golden=inside(options.root,options.fft_reference.empty()?fs::path(defaults.at("reference").at("path").get<std::string>()):options.fft_reference);
            require(hash(source)==(options.input_sha.empty()?defaults.at("input").at("sha256").get<std::string>():options.input_sha)&&
                hash(golden)==(options.reference_sha.empty()?defaults.at("reference").at("sha256").get<std::string>():options.reference_sha),"FFT preflight SHA differs");
            require(fs::file_size(source)==((options.fft_mode&2)?16384u:8192u)&&fs::file_size(source)==fs::file_size(golden),"FFT preflight extent differs");
        }
        cpu_set_t available;CPU_ZERO(&available);
        if(sched_getaffinity(0,sizeof available,&available)||!CPU_ISSET(2,&available))errors.push_back("CPU2 unavailable");
        for(const auto& path:{"/dev/mem","/dev/udmabuf0","/sys/class/u-dma-buf/udmabuf0/sync_offset",
            "/sys/class/u-dma-buf/udmabuf0/sync_size","/sys/class/u-dma-buf/udmabuf0/sync_direction","/sys/class/u-dma-buf/udmabuf0/sync_for_device","/sys/class/u-dma-buf/udmabuf0/sync_for_cpu"})
            if(access(path,R_OK|W_OK))errors.push_back(std::string("missing access: ")+path);
        std::ifstream state("/sys/class/fpga_manager/fpga0/state");std::string value;std::getline(state,value);
        report["fpga_manager_state"]=value;if(value!="operating")errors.push_back("FPGA Manager not operating");
        if(!eo_sdk_available())errors.push_back("real localized FPGA adapter not compiled");
        report["live_rp0_identity_independently_readable_before_run"]=false;
        report["requires_user_prepared_fixed_config"]=true;report["errors"]=errors;report["ready_for_run"]=errors.empty();
        std::cout<<report.dump(2)<<std::endl;
        if(!options.run)return errors.empty()?0:2;
        require(errors.empty()&&options.ack,"run requires ready inspection and explicit fixed-configuration/candidate-protocol acknowledgment");
        cpu_set_t target;CPU_ZERO(&target);CPU_SET(2,&target);
        const int affinity=pthread_setaffinity_np(pthread_self(),sizeof target,&target);
        require(!affinity&&sched_getcpu()==2,"CPU2 affinity failed: "+std::to_string(affinity));
        require(!fs::exists(options.output),"output already exists; preserve results");fs::create_directories(options.output);
        report_path=options.output/"result.json";report["actual_control_core"]=sched_getcpu();persist();
        std::signal(SIGINT,stop);std::signal(SIGTERM,stop);
        const auto rgb=read_bytes(inside(options.root,references.at("assets").at("hard_rgb").at("path").get<std::string>()));
        auto image_reference=read_bytes(inside(options.root,references.at("assets").at("hard_tensor").at("path").get<std::string>()));image_reference.resize(819200);
        std::vector<uint8_t> image(1638400),input,fft_reference;
        for(size_t pixel=0;pixel<204800;pixel++)for(unsigned channel=0;channel<4;channel++){
            unsigned sample=channel<3?rgb[pixel*3+channel]:0;
            if(sample==141||sample==161||sample==181||sample==201||sample==221)--sample;
            image[pixel*8+channel*2]=sample;
        }
        std::vector<DagNmsBox> boxes;std::vector<uint32_t> mask;
        if(options.stage=="nms"){
            boxes.resize(options.boxes);mask.resize((boxes.size()+31)/32);
            for(size_t index=0;index<boxes.size();index++){
                const auto pair=index/2;const unsigned category=(pair%3+((index%2&&pair%5==0)?1:0))%3;
                boxes[index]={uint16_t(pair%128*16),uint16_t(pair/128*16),uint16_t(pair%128*16+8),uint16_t(pair/128*16+8),uint16_t(category)};
            }
            require(!dag_nms_oracle(boxes.data(),boxes.size(),mask.data()),"existing CPU NMS oracle failed");input.resize(24+12*boxes.size());
            report["nms_boxes"]=boxes.size();report["nms_input_source"]="DETERMINISTIC_DUPLICATE_PAIRS_CLASS_AWARE_EXISTING_INTEGER_ORACLE_V1";
        }else{
            const auto& defaults=contract.at("default_fft");
            require(options.fft_mode==1||(!options.fft_input.empty()&&!options.fft_reference.empty()&&!options.input_sha.empty()&&!options.reference_sha.empty()),"nondefault FFT/IFFT mode requires explicit verified input/reference/SHA");
            const auto source=options.fft_input.empty()?inside(options.root,defaults.at("input").at("path").get<std::string>()):inside(options.root,options.fft_input);
            const auto golden=options.fft_reference.empty()?inside(options.root,defaults.at("reference").at("path").get<std::string>()):inside(options.root,options.fft_reference);
            const auto source_sha=options.input_sha.empty()?defaults.at("input").at("sha256").get<std::string>():options.input_sha;
            const auto golden_sha=options.reference_sha.empty()?defaults.at("reference").at("sha256").get<std::string>():options.reference_sha;
            require(hash(source)==source_sha&&hash(golden)==golden_sha,"FFT input/reference SHA differs");
            input=read_bytes(source);fft_reference=read_bytes(golden);
            require(input.size()==((options.fft_mode&2)?16384u:8192u)&&input.size()==fft_reference.size(),"FFT IQ16 extent differs");
            report["fft_mode"]=options.fft_mode;report["fft_input_sha256"]=source_sha;report["fft_reference_sha256"]=golden_sha;
        }
        require(!interrupted,"interrupted before hardware initialization; no new device operation");
        fs::current_path(inside(options.root,"data/eo"));
        EoSession session((options.output/"device").string());require(session.configure_npu_timing(true),"FPGA-only ownership setup failed");
        report["hardware_initialization_attempted"]=true;persist();
        require(session.initialize(),"FPGA-only hardware initialization failed; retain leases");
        report["hardware_initialized"]=true;persist();
        for(unsigned iteration=0;iteration<2;iteration++){
            require(!interrupted,"interrupted; no new probe");
            const unsigned sequence=iteration+1;
            if(options.stage=="nms")require(!dag_nms_encode(boxes.data(),boxes.size(),sequence,input.data(),input.size()),"NMS encoding failed");
            const auto prefix=iteration?"handoff":"serial";
            std::vector<uint8_t> rp0_output(options.stage=="nms"?32+4*mask.size():input.size()),image_output(819200);
            report["hardware_executed"]=true;persist();
            const auto actual=session.dual_rp_probe(input,rp0_output,image,image_output,iteration!=0,options.stage=="nms"?-1:options.fft_mode);
            report[prefix]=observation(actual);
            save(options.output/(std::string(prefix)+"-rp0.bin"),rp0_output);save(options.output/(std::string(prefix)+"-image.bin"),image_output);
            bool numeric=rp0_output==fft_reference;
            if(options.stage=="nms"){
                numeric=!dag_nms_header(rp0_output.data(),rp0_output.size(),boxes.size(),sequence);
                for(size_t index=0;index<mask.size();index++)numeric=numeric&&dag_le32(rp0_output.data()+32+4*index)==mask[index];
            }
            report[prefix]["rp0_reference_bit_exact"]=numeric;report[prefix]["image_reference_bit_exact"]=image_output==image_reference;
            report[prefix]["rp0_output_sha256"]=hash(options.output/(std::string(prefix)+"-rp0.bin"));
            report[prefix]["image_output_sha256"]=hash(options.output/(std::string(prefix)+"-image.bin"));persist();
            require(actual.success&&numeric&&image_output==image_reference,std::string(prefix)+" hardware or numerical baseline failed; no further operation or retry");
        }
        session.shutdown();report["handoff_verified"]=true;report["passed"]=true;
        report["outcome"]="PHASE_HANDOFF_NUMERIC_PASS_COMPUTE_OVERLAP_UNPROVEN";
        persist();std::cout<<report.dump(2)<<std::endl;return 0;
    }catch(const std::exception& error){
        report["error"]=error.what();report["passed"]=false;
        try{persist();}catch(...){}
        std::cerr<<report.dump(2)<<std::endl;return 2;
    }
}
