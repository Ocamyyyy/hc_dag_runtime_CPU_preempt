#include "model/scheduling_contract.h"
#include "icraft-xir/utils/json.hpp"
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <stdexcept>

extern "C" int sha256_fd(int,char[65]);

namespace chapter4 {
namespace {
std::string file_digest(const std::filesystem::path& path) {
    const int descriptor=open(path.c_str(),O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(descriptor<0)throw std::runtime_error("missing frozen payload: "+path.string());
    char digest[65]{};const int status=sha256_fd(descriptor,digest);close(descriptor);
    if(status)throw std::runtime_error("cannot hash frozen payload");
    return digest;
}
std::filesystem::path payload_path(const std::filesystem::path& root,const std::string& name) {
    const std::filesystem::path relative(name);
    if(relative.is_absolute() || name.find(':')!=std::string::npos || name.find('\\')!=std::string::npos)
        throw std::invalid_argument("non-local frozen payload path");
    for(const auto& part:relative)if(part=="..")throw std::invalid_argument("frozen payload traversal");
    const auto path=std::filesystem::canonical(root/relative);
    const auto inside=path.lexically_relative(root);
    if(inside.empty() || *inside.begin()==".." || !std::filesystem::is_regular_file(path))
        throw std::invalid_argument("frozen payload escapes package");
    return path;
}
}

FrozenDeployment FrozenDeployment::load(const std::string& package_root,const std::string& expected_manifest_sha256) {
    using Json=nlohmann::json;
    const auto root=std::filesystem::canonical(package_root);
    const auto manifest_path=root/"manifest.json";
    const auto identity=file_digest(manifest_path);
    const bool version2=identity=="70a51eeb9816710e1a118944f31a7b1b60707c097cf0f2b5b909799d97b79004";
    const bool external=!expected_manifest_sha256.empty();
    if(external && (expected_manifest_sha256.size()!=64 || identity!=expected_manifest_sha256))throw std::invalid_argument("deployment manifest differs from explicit pin");
    if(!external && !version2 && identity!="7fa8bbb8ea44ac410f4276dce654592763f18da7425e881da60bdab23c85eae1")
        throw std::invalid_argument("manifest differs from pinned formal v1/v2 deployment");
    std::ifstream manifest_stream(manifest_path);const auto manifest=Json::parse(manifest_stream);
    if(!external && manifest.at("release")!=(version2?"chapter4-formal-dual-soft-20261229-v2":"chapter4-formal-dual-soft-20261229"))
        throw std::invalid_argument("wrong frozen release");
    if(!external && version2 && (manifest.at("candidate").at("mapping_id")!="72ee495fa78ee209" ||
        manifest.at("candidate").at("seed")!=91834))throw std::invalid_argument("wrong v2 QHA candidate");
    std::set<std::string> listed;
    for(const auto& item:manifest.at("files")) {
        const auto name=item.at("path").get<std::string>();
        if(!listed.insert(name).second)throw std::invalid_argument("duplicate frozen payload");
        const auto path=payload_path(root,name);
        if(std::filesystem::file_size(path)!=item.at("bytes").get<uint64_t>() || file_digest(path)!=item.at("sha256"))
            throw std::invalid_argument("frozen payload size/SHA mismatch: "+name);
    }
    std::ifstream sums(root/"SHA256SUMS");std::string line;
    if(!sums)throw std::runtime_error("missing frozen checksum list");
    std::set<std::string> checked;
    while(std::getline(sums,line)) {
        if(line.size()<67 || line.substr(64,2)!="  ")throw std::invalid_argument("invalid frozen checksum list");
        const auto name=line.substr(66);
        if((!listed.count(name) && name!="manifest.json") || !checked.insert(name).second ||
           file_digest(payload_path(root,name))!=line.substr(0,64))throw std::invalid_argument("checksum list mismatch");
    }
    auto expected=listed;expected.insert("manifest.json");
    if(checked!=expected)throw std::invalid_argument("incomplete frozen checksum list");
    expected.insert("SHA256SUMS");
    for(const auto& entry:std::filesystem::recursive_directory_iterator(root))
        if(entry.is_symlink() || (entry.is_regular_file() && !expected.count(entry.path().lexically_relative(root).generic_string())))
            throw std::invalid_argument("unexpected frozen package entry");
    std::ifstream scenario_stream(root/"frozen_scenario.json");const auto scenario=Json::parse(scenario_stream);
    if(scenario.at("analysis_mode")!="FIXED_DETERMINISTIC_ENGINEERING_BUDGET" ||
       scenario.at("task_instances").size()!=4 || scenario.at("early_real_completion_callback_enabled")!=false ||
       scenario.at("hard_resident_dpr_skip_enabled")!=false)throw std::invalid_argument("unsupported deployment semantics");
    FrozenDeployment result;std::map<int,std::string> names;
    result.release=manifest.at("release").get<std::string>();
    result.release_commit=external?manifest.value("release_commit",std::string("EXPLICIT_MANIFEST_PIN")):version2?"167a0c14f8695eb932bd55deae16de5c800c07e7":
        "51323ca00819b0d93b9d08925987faafca226166";
    result.manifest_sha256=identity;
    result.mapping_id=scenario.at("selection").value("mapping_id",std::string{});
    for(const auto& instance:scenario.at("task_instances")) {
        const int identity=instance.at("task_id").get<int>();
        if(!names.emplace(identity,instance.at("name").get<std::string>()).second)throw std::invalid_argument("duplicate task instance");
        result.max_active_jobs[identity]=instance.at("max_active_jobs").get<unsigned>();
    }
    result.contract=Contract::load((root/"runtime_interface.json").string(),
        external?file_digest(root/"runtime_interface.json"):version2?"8a15e7900abb66ee15d00cfa18a0d0790567fddfab7c9c4dfa5b4ea1700901e6":
        "d8837128a916cf4e0cfb7fc4a7260ec6c1adb8438347dd5711fb33bbb17ef9ef",names);
    result.window_start=scenario.at("experiment_window").at("start_ms").get<Tick>();
    result.window_end=scenario.at("experiment_window").at("end_ms").get<Tick>();
    result.policy_weights=scenario.at("soft_policy").get<std::map<std::string,double>>();
    if(result.window_start!=0 || result.window_end<=0 || result.contract.initial_rm.at(10)!="Bypass" ||
       result.contract.initial_rm.at(11)!="Bypass")throw std::invalid_argument("frozen window/initial RP mismatch");
    for(const auto& instance:scenario.at("task_instances")) {
        const int identity=instance.at("task_id");const auto& task=result.contract.tasks.at(identity);
        if(task.period!=instance.at("period_ms") || task.offset!=instance.at("offset_ms") || result.max_active_jobs.at(identity)!=3)
            throw std::invalid_argument("task period/offset/capacity mismatch");
    }
    return result;
}

TaskTemplate FrozenDeployment::instantiate(int task_id, const std::map<std::string,ExecutionBinding>& bindings) const {
    auto prototype = instantiate_template(contract,task_id,bindings);
    if (!contract.tasks.at(task_id).hard) {
        prototype.max_active_jobs = max_active_jobs.at(task_id);
        prototype.drop_incoming_when_full = true;
    }
    return prototype;
}
}
