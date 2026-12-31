#include "model/scheduling_contract.h"
#include "icraft-xir/utils/json.hpp"
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <stdexcept>
#include <algorithm>

extern "C" int sha256_fd(int,char[65]);

namespace chapter4 {
void FiniteReleasePlan::validate(const FrozenDeployment& deployment) const {
    if (!deployment.single_job_only || deployment.contract.tasks.size()!=4 ||
        manifest_sha256!=deployment.manifest_sha256 || mapping_id!=deployment.mapping_id ||
        counts.size()!=deployment.contract.tasks.size() || shutdown_grace_ms<60000 || shutdown_grace_ms>600000)
        throw std::invalid_argument("finite functional plan differs from verified parent or shutdown allowance");
    for (const auto& entry:deployment.contract.tasks)
        if (!counts.count(entry.first) || counts.at(entry.first)!=2)
            throw std::invalid_argument("finite functional validation requires exactly two releases per task");
}

Tick FiniteReleasePlan::last_release(const Contract& contract) const {
    Tick last=0;
    for (const auto& entry:counts) {
        const auto& task=contract.tasks.at(entry.first);
        if(entry.second!=2 || task.period<=0 || task.offset<0)
            throw std::invalid_argument("invalid finite release range");
        last=std::max(last,checked_add(task.offset,task.period));
    }
    return last;
}

Tick FiniteReleasePlan::last_hard_deadline(const Contract& contract) const {
    Tick last=0;
    for (const auto& entry:counts) {
        const auto& task=contract.tasks.at(entry.first);
        if(task.hard)last=std::max(last,checked_add(checked_add(task.offset,task.period),task.deadline.value()));
    }
    return last;
}

Tick FiniteReleasePlan::minimum_timeout_ms(const Contract& contract) const {
    const auto boundary=std::max(last_release(contract),last_hard_deadline(contract));
    if(contract.tick_ns<=0 || boundary>INT64_MAX/contract.tick_ns)
        throw std::invalid_argument("finite timeout overflow");
    const auto nanoseconds=boundary*contract.tick_ns;
    return checked_add(nanoseconds/1000000+(nanoseconds%1000000!=0),shutdown_grace_ms);
}

std::map<int,unsigned> experiment_release_counts(const FrozenDeployment& deployment,
    bool single_job,Tick window_end,const FiniteReleasePlan* finite,bool functional_window) {
    if(functional_window&&(single_job||finite))throw std::invalid_argument("functional window is exclusive with fixed release plans");
    if(finite) {
        if(single_job)throw std::invalid_argument("finite plan and single-Job gating are exclusive");
        finite->validate(deployment);
        return finite->counts;
    }
    if(window_end<=deployment.window_start)throw std::invalid_argument("empty experiment release window");
    if(deployment.single_job_only&&!single_job&&!functional_window)
        throw std::invalid_argument("functional contract does not authorize periodic deployment");
    std::map<int,unsigned> counts;
    for(const auto& entry:deployment.contract.tasks) {
        auto count=release_count(entry.second,single_job,window_end);
        const auto limit=deployment.release_limits.find(entry.first);
        if(limit!=deployment.release_limits.end()&&!functional_window)count=std::min(count,limit->second);
        counts.emplace(entry.first,count);
    }
    return counts;
}

Tick window_drain_timeout_ms(const FrozenDeployment& deployment,Tick window_end,
    const std::map<int,unsigned>& counts,Tick grace_ms){
    Tick end=window_end;
    for(const auto& entry:counts)if(entry.second){const auto& task=deployment.contract.tasks.at(entry.first);
        if(task.hard){
            if(!task.deadline||!task.period||entry.second-1>static_cast<uint64_t>(INT64_MAX/task.period))
                throw std::invalid_argument("Hard deadline or release range unavailable");
            end=std::max(end,checked_add(checked_add(task.offset,(entry.second-1)*task.period),*task.deadline));
        }
    }
    if(deployment.contract.tick_ns<=0||end>INT64_MAX/deployment.contract.tick_ns)
        throw std::overflow_error("drain deadline overflows nanoseconds");
    const auto ns=end*deployment.contract.tick_ns;
    return checked_add(ns/1000000+(ns%1000000!=0),grace_ms);
}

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

FiniteReleasePlan FiniteReleasePlan::load(const std::string& path,const FrozenDeployment& deployment) {
    std::ifstream stream(path);
    if(!stream)throw std::invalid_argument("missing finite functional release plan");
    const auto value=nlohmann::json::parse(stream);
    if(value.at("schema")!="formal-finite-release-plan-v1" || !value.at("functional_only").get<bool>() ||
       value.at("periodic_deadline_certified").get<bool>() || value.at("task_parameter_policy")!="UNCHANGED_PARENT_CONTRACT")
        throw std::invalid_argument("finite plan must be explicitly functional only, not a periodic RTA certificate");
    FiniteReleasePlan result;
    result.manifest_sha256=value.at("parent_manifest_sha256");result.mapping_id=value.at("parent_mapping_id");
    result.shutdown_grace_ms=value.at("shutdown_grace_ms");
    for(const auto& entry:value.at("release_counts").items()) {
        const int identity=std::stoi(entry.key());
        if(entry.key()!=std::to_string(identity) || !entry.value().is_number_integer() || entry.value().get<int64_t>()!=2 ||
           !result.counts.emplace(identity,2).second)throw std::invalid_argument("invalid finite release count");
    }
    result.source_sha256=file_digest(path);
    result.validate(deployment);
    return result;
}

FrozenDeployment FrozenDeployment::load(const std::string& package_root,const std::string& expected_manifest_sha256) {
    using Json=nlohmann::json;
    const auto root=std::filesystem::canonical(package_root);
    const auto manifest_path=root/"manifest.json";
    const auto identity=file_digest(manifest_path);
    const bool functional=identity=="bc67ea6e49a98587a75ade3d1d1fc095307e161816985daf4e8c89ae36e81480";
    const bool r22=identity=="ef219a2be95a982cfd1f152f90f0925f83f82cc3888b5b26834e920792821b08";
    const bool version2=identity=="70a51eeb9816710e1a118944f31a7b1b60707c097cf0f2b5b909799d97b79004";
    const bool external=!expected_manifest_sha256.empty();
    if(external && (expected_manifest_sha256.size()!=64 || identity!=expected_manifest_sha256))throw std::invalid_argument("deployment manifest differs from explicit pin");
    if(!external && !r22 && !functional && !version2 && identity!="7fa8bbb8ea44ac410f4276dce654592763f18da7425e881da60bdab23c85eae1")
        throw std::invalid_argument("manifest differs from pinned formal v1/v2 deployment");
    std::ifstream manifest_stream(manifest_path);const auto manifest=Json::parse(manifest_stream);
    if(!external && !r22 && !functional && manifest.at("release")!=(version2?"chapter4-formal-dual-soft-20261229-v2":"chapter4-formal-dual-soft-20261229"))
        throw std::invalid_argument("wrong frozen release");
    if(!external && version2 && (manifest.at("candidate").at("mapping_id")!="72ee495fa78ee209" ||
        manifest.at("candidate").at("seed")!=91834))throw std::invalid_argument("wrong v2 QHA candidate");
    std::set<std::string> listed;
    for(const auto& item:manifest.at("files")) {
        const auto name=item.at("path").get<std::string>();
        if(!listed.insert(name).second)throw std::invalid_argument("duplicate frozen payload");
        const auto path=payload_path(root,name);
        if((item.contains("bytes") && std::filesystem::file_size(path)!=item.at("bytes").get<uint64_t>()) ||
           (!functional && !item.contains("bytes")) || file_digest(path)!=item.at("sha256"))
            throw std::invalid_argument("frozen payload size/SHA mismatch: "+name);
    }
    std::ifstream sums(root/"SHA256SUMS");std::string line;
    if(!sums)throw std::runtime_error("missing frozen checksum list");
    std::set<std::string> checked;
    while(std::getline(sums,line)) {
        if(!line.empty() && line.back()=='\r')line.pop_back();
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
    if(r22){
        const auto read=[&](const char* name){std::ifstream stream(root/name);return Json::parse(stream);};
        const auto interface=read("runtime_interface.json"),plan=read("release_plan.json"),budgets=read("execution_budget.json");
        if(manifest.at("candidate").at("mapping_id")!="4c31c2b7d7e6b532"||manifest.at("MODEL_EXPERIMENT_READY")!=true||
            manifest.at("DEPLOYMENT_APPROVED")!=false||interface.at("DEPLOYMENT_APPROVED")!=false||
            interface.at("hard_tasks")!=budgets.at("hard_tasks")||interface.at("soft_tasks")!=budgets.at("soft_tasks"))
            throw std::invalid_argument("r22 selected execution/deployment identity differs");
        FrozenDeployment result;std::map<int,std::string> names;size_t soft_index=0;
        for(const auto& item:interface.at("task_contracts")){
            const int identity=item.at("criticality")=="hard"?item.at("priority").get<int>():
                interface.at("soft_tasks").at(soft_index++).at("task_id").get<int>();
            if(identity<0||!names.emplace(identity,item.at("name").get<std::string>()).second)
                throw std::invalid_argument("r22 task instance names ambiguous");
            result.max_active_jobs[identity]=item.at("max_active_jobs").is_null()?0:item.at("max_active_jobs").get<unsigned>();
        }
        result.contract=Contract::load((root/"runtime_interface.json").string(),file_digest(root/"runtime_interface.json"),names);
        result.contract.frozen_wait_window_feedback=true;
        result.release=manifest.at("release_ref");result.release_commit="ff5ea2f4c74cce041cae3038f0de7e813ecad7aa";
        result.mapping_id=manifest.at("candidate").at("mapping_id");result.manifest_sha256=identity;
        result.window_start=plan.at("window").at(0);result.window_end=plan.at("window").at(1);
        result.policy_weights={{"weight_aoi",1},{"weight_progress",1},{"weight_queue",.5},{"weight_reuse",.5},
            {"weight_reconfiguration",.25},{"weight_occupancy",.25}};
        for(const auto& item:plan.at("tasks")){
            const auto found=std::find_if(result.contract.tasks.begin(),result.contract.tasks.end(),[&](const auto& entry){return entry.second.name==item.at("name");});
            if(found==result.contract.tasks.end())throw std::invalid_argument("release task missing");
            const auto& task=found->second;const auto times=item.at("releases_ms").get<std::vector<Tick>>();
            if(task.period!=item.at("period_ms")||task.offset!=item.at("offset_ms")||
                times.size()!=release_count(task,false,result.window_end))throw std::invalid_argument("r22 release plan differs from periodic contract");
            for(size_t index=0;index<times.size();++index)if(times[index]!=task.offset+index*task.period)
                throw std::invalid_argument("r22 release phase changed");
        }
        return result;
    }
    std::ifstream scenario_stream(root/"frozen_scenario.json");const auto scenario=Json::parse(scenario_stream);
    if(scenario.at("analysis_mode")!="FIXED_DETERMINISTIC_ENGINEERING_BUDGET" ||
       (!functional && (
       scenario.at("task_instances").size()!=4 || scenario.at("early_real_completion_callback_enabled")!=false ||
       scenario.at("hard_resident_dpr_skip_enabled")!=false)))throw std::invalid_argument("unsupported deployment semantics");
    FrozenDeployment result;std::map<int,std::string> names;
    result.release=functional?manifest.at("frozen_release_tag").get<std::string>():manifest.at("release").get<std::string>();
    result.release_commit=external?manifest.value("release_commit",std::string("EXPLICIT_MANIFEST_PIN")):version2?"167a0c14f8695eb932bd55deae16de5c800c07e7":
        "51323ca00819b0d93b9d08925987faafca226166";
    result.manifest_sha256=identity;
    if(functional){
        result.release_commit="878969d7c20a8a99b04b67d1e43d90135d9f886d";
        std::ifstream candidate_stream(root/"candidate_identity.json");
        result.mapping_id=Json::parse(candidate_stream).at("mapping_id").get<std::string>();
    }else result.mapping_id=scenario.at("selection").value("mapping_id",std::string{});
    for(const auto& instance:scenario.at("task_instances")) {
        const int identity=instance.at("task_id").get<int>();
        if(!names.emplace(identity,instance.at("name").get<std::string>()).second)throw std::invalid_argument("duplicate task instance");
        result.max_active_jobs[identity]=functional && instance.at("max_active_jobs").is_null()?0:
            instance.at("max_active_jobs").get<unsigned>();
    }
    result.contract=Contract::load((root/"runtime_interface.json").string(),
        (external||functional)?file_digest(root/"runtime_interface.json"):version2?"8a15e7900abb66ee15d00cfa18a0d0790567fddfab7c9c4dfa5b4ea1700901e6":
        "d8837128a916cf4e0cfb7fc4a7260ec6c1adb8438347dd5711fb33bbb17ef9ef",names);
    if(functional){
        std::ifstream plan_stream(root/"single_job_release_plan.json"),applicability_stream(root/"w3_applicability.json");
        const auto plan=Json::parse(plan_stream),applicability=Json::parse(applicability_stream);
        if(plan.at("schema")!="chapter4-backend-release-plan-v1" || plan.at("mode")!="single_job" ||
           plan.at("analysis_periods_and_path_budgets_unchanged")!=true || plan.at("total_compute_nodes")!=51 ||
           applicability.at("preserve_online_hard_safe_admission")!=true || applicability.at("periodic_deployment_approved")!=false)
            throw std::invalid_argument("unsupported single-Job functional release");
        result.single_job_only=true;
        result.serial_deadline_certified=applicability.at("serial_hard_deadline_guarantee_proven").get<bool>();
        for(const auto& entry:plan.at("tasks")){
            const int task_id=entry.at("task_id");const auto& task=result.contract.tasks.at(task_id);
            if(entry.at("max_releases")!=1 || entry.at("period_ms")!=task.period || entry.at("offset_ms")!=task.offset ||
               !result.release_limits.emplace(task_id,1).second)throw std::invalid_argument("release plan differs from analysis");
            result.window_end=std::max(result.window_end,checked_add(task.offset,task.period));
        }
        if(result.release_limits.size()!=4)throw std::invalid_argument("incomplete release plan");
    }else{
        result.window_start=scenario.at("experiment_window").at("start_ms").get<Tick>();
        result.window_end=scenario.at("experiment_window").at("end_ms").get<Tick>();
    }
    result.policy_weights=scenario.at("soft_policy").get<std::map<std::string,double>>();
    if(result.window_start!=0 || result.window_end<=0 || result.contract.initial_rm.at(10)!="Bypass" ||
       result.contract.initial_rm.at(11)!="Bypass")throw std::invalid_argument("frozen window/initial RP mismatch");
    for(const auto& instance:scenario.at("task_instances")) {
        const int identity=instance.at("task_id");const auto& task=result.contract.tasks.at(identity);
        if(task.period!=instance.at("period_ms") || task.offset!=instance.at("offset_ms") ||
           ((!functional || !task.hard) && result.max_active_jobs.at(identity)!=3))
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
