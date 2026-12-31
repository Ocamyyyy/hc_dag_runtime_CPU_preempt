#include "applications/eo.h"
#include "runtime/cpu_topology.h"
#include "icraft-xir/utils/json.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>

extern "C" int sha256_fd(int,char[65]);
namespace {
using Json=nlohmann::json;
namespace fs=std::filesystem;
void require(bool value,const std::string& message){if(!value)throw std::runtime_error(message);}
Json read_json(const fs::path& path){std::ifstream input(path);require(bool(input),"missing JSON: "+path.string());return Json::parse(input);}
std::string hash(const fs::path& path){const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);char value[65]{};
    require(descriptor>=0,"asset open failed: "+path.string());const auto status=sha256_fd(descriptor,value);close(descriptor);require(!status,"SHA failed");return value;}
fs::path inside(const fs::path& root,const std::string& name){const auto path=fs::weakly_canonical(root/name),relative=path.lexically_relative(root);
    require(!relative.empty()&&*relative.begin()!="..","asset path escapes root");return path;}
std::vector<uint8_t> bytes(const fs::path& path){std::ifstream stream(path,std::ios::binary);std::vector<uint8_t> result(fs::file_size(path));
    require(bool(stream.read(reinterpret_cast<char*>(result.data()),result.size())),"asset read failed");return result;}
void save(const fs::path& path,const std::vector<uint8_t>& data){std::ofstream output(path,std::ios::binary);
    output.write(reinterpret_cast<const char*>(data.data()),data.size());output.close();require(bool(output),"output archive failed");}
}
int main(int argc,char** argv){
    Json report{{"schema","try9-local-rp0-dpr-soft-writer-v1"},{"hardware_executed",false},{"passed",false},
        {"npu_sessions_created",0},{"compute_configuration_overlap_proven",false},{"runtime_local_dpr_qualified",false}};
    fs::path destination;
    try{
        fs::path root=".",firmware="/lib/firmware",output="runs/r21-local-dpr";
        bool run=false,inspect=false,ack=false;
        for(int index=1;index<argc;++index){const std::string option=argv[index];
            if(option=="--run")run=true;
            else if(option=="--inspect-only")inspect=true;
            else if(option=="--acknowledge-local-dpr-experiment")ack=true;
            else{require(++index<argc,"missing option value");
                if(option=="--root")root=argv[index];else if(option=="--firmware-root")firmware=argv[index];
                else if(option=="--output")output=argv[index];else throw std::runtime_error("unknown option");}
        }
        require(!(run&&inspect),"run and inspect conflict");root=fs::canonical(root);output=fs::absolute(output);
        const auto inventory=read_json(inside(root,"config/hardware/formal_joint_try9.json"));
        const auto references=read_json(inside(root,"config/applications/eo_reference.json"));
        const auto catalog=read_json(inside(root,"config/assets/local_assets.json"));
        std::map<std::string,Json> bindings;
        for(const auto& item:inventory.at("firmware"))if(item.at("rm")=="FFT"||item.at("rm")=="NMS"||item.at("rm")=="ImageMake"){
            const auto file=firmware/item.at("basename").get<std::string>();
            require(fs::is_regular_file(file)&&!fs::is_symlink(file)&&fs::file_size(file)==item.at("bytes")&&hash(file)==item.at("sha256"),"firmware mismatch: "+file.string());
            bindings[item.at("rm").get<std::string>()]=item;
        }
        require(bindings.size()==3,"three matched RMs required");
        for(const auto& group:catalog.at("groups"))for(const auto& item:group.at("files")){
            const auto name=item.at("path").get<std::string>();if(name.rfind("data/eo/",0)!=0)continue;
            const auto file=inside(root,name);require(fs::is_regular_file(file)&&fs::file_size(file)==item.at("bytes")&&hash(file)==item.at("sha256"),"EO bootstrap asset mismatch");
        }
        for(const char* key:{"soft_wide","soft_tensor"}){const auto& asset=references.at("assets").at(key);
            const auto file=inside(root,asset.at("path"));require(fs::file_size(file)==asset.at("bytes")&&hash(file)==asset.at("sha256"),"reference identity mismatch");}
        std::ifstream flags("/sys/class/fpga_manager/fpga0/flags"),state("/sys/class/fpga_manager/fpga0/state");std::string flag,status;flags>>flag;state>>status;
        require((flag=="1"||flag=="0x1"||flag=="00000001")&&status=="operating"&&
            access("/sys/class/fpga_manager/fpga0/firmware",W_OK)==0,"user-prepared flags=1 and operating writable FPGA Manager required");
        require(eo_sdk_available(),"localized real EO adapter required");
        report["ready_for_run"]=true;report["source_RP1"]="ImageMake640x352";report["target_RP0"]="FFT_to_NMS";
        if(!run){std::cout<<report.dump(2)<<'\n';return 0;}
        require(ack,"explicit --acknowledge-local-dpr-experiment required");
        require(!fs::exists(output),"output must be new; no overwrite/retry");fs::create_directories(output);destination=output/"result.json";
        const auto topology=RuntimeCpuTopology::load(inside(root,"config/runtime/measured_three_core.conf").string());
        const auto affinity=bind_current_thread(topology.device_core);require(!affinity.error&&sched_getcpu()==topology.device_core,"control affinity failed");
        report["actual_core"]=sched_getcpu();
        auto session=std::make_shared<EoSession>((output/"device").string(),true);
        require(session->configure_npu_timing(true)&&session->configure_shared_device(fs::canonical(firmware).string()),"FPGA-only session setup failed");
        fs::current_path(inside(root,"data/eo"));report["hardware_executed"]=true;require(session->initialize(),"fresh cold exclusive session initialization failed");
        for(const auto& entry:std::vector<std::pair<std::string,int>>{{"FFT",100},{"ImageMake",310}}){
            const auto& bit=bindings.at(entry.first);ReconfigurationRequest request{static_cast<uint64_t>(entry.second),bit.at("resource_id"),bit.at("rp_id"),entry.second,bit.at("configuration_id"),0};
            const auto result=session->configure(request,bit.at("basename"),bit.at("bytes"),bit.at("sha256"),entry.first);
            require(result.success,"initial fixed RM CONFIG failed");
        }
        auto input=bytes(inside(root,references.at("assets").at("soft_wide").at("path")));
        const auto reference=bytes(inside(root,references.at("assets").at("soft_tensor").at("path")));
        std::vector<uint8_t> baseline(901120),actual(901120);const auto& target=bindings.at("NMS");
        const auto observation=session->image_local_dpr_probe(input,baseline,actual,target.at("basename"),target.at("bytes"),target.at("sha256"));
        save(output/"serial.bin",baseline);save(output/"local_dpr.bin",actual);
        report["timeline"]=observation.timeline;report["error"]=observation.error;
        report["writer_before_load"]=observation.writer_before;report["writer_after_load"]=observation.writer_after;
        report["writer_active_observed_before_load"]=(observation.writer_before&0x10u)!=0;
        report["serial_bit_exact"]=baseline==reference;report["local_dpr_bit_exact"]=actual==reference;
        report["actual_output_sha256"]=hash(output/"local_dpr.bin");
        report["passed"]=observation.success&&baseline==reference&&actual==reference;
        report["outcome"]=report.at("passed").get<bool>()?"LOCAL_DPR_RESULT_PRESERVED_COMPUTE_OVERLAP_UNPROVEN":"FAILED_RETAIN_LEASE_NO_RETRY";
        session->shutdown();
        std::ofstream(destination)<<report.dump(2)<<'\n';std::cout<<report.dump(2)<<'\n';return report.at("passed").get<bool>()?0:1;
    }catch(const std::exception& error){report["error"]=error.what();report["ready_for_run"]=false;
        if(!destination.empty())std::ofstream(destination)<<report.dump(2)<<'\n';std::cout<<report.dump(2)<<'\n';return 2;}
}
