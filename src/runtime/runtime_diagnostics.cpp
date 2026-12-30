#include "runtime/runtime_diagnostics.h"
#include "icraft-xir/utils/json.hpp"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fcntl.h>
#include <fstream>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <thread>
#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
std::atomic<int> descriptor{-1};
std::mutex lifecycle;
std::mutex state_mutex;
std::condition_variable wake;
std::thread monitor;
bool stopping=false;
std::string last_stage;
int64_t last_change=0;
int64_t stamp() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
std::string read_proc(const char* path) {
    std::ifstream input(path);
    std::string result,line;
    while (result.size()<16384 && std::getline(input,line)) result+=line+'\n';
    return result;
}
nlohmann::json cgroup_snapshot() {
    nlohmann::json result=nlohmann::json::object();
    const auto membership=read_proc("/proc/self/cgroup");result["membership"]=membership;
    std::istringstream lines(membership);std::string line;
    while(std::getline(lines,line)) {
        const auto first=line.find(':');const auto second=line.find(':',first==std::string::npos?0:first+1);
        if(first==std::string::npos||second==std::string::npos)continue;
        const auto controls=line.substr(first+1,second-first-1);
        const auto relative=std::filesystem::path(line.substr(second+1)).relative_path();
        bool invalid=false;for(const auto& component:relative)if(component=="..")invalid=true;
        if(invalid)continue;
        if(controls.empty()) {
            const auto base=std::filesystem::path("/sys/fs/cgroup")/relative;
            for(const char* name:{"memory.current","memory.max","memory.peak","memory.events","memory.swap.current"})
                result[name]=read_proc((base/name).c_str());
        }else if((","+controls+",").find(",memory,")!=std::string::npos) {
            const auto base=std::filesystem::path("/sys/fs/cgroup/memory")/relative;
            for(const char* name:{"memory.usage_in_bytes","memory.limit_in_bytes","memory.max_usage_in_bytes","memory.failcnt","memory.oom_control"})
                result[name]=read_proc((base/name).c_str());
        }
    }
    return result;
}
std::string reclaim_counters() {
    std::istringstream input(read_proc("/proc/vmstat"));std::string line,result;
    while(std::getline(input,line))for(const char* prefix:{"oom_kill ","pgscan_direct", "pgsteal_direct", "allocstall", "pswpin ", "pswpout "})
        if(line.compare(0,std::char_traits<char>::length(prefix),prefix)==0)result+=line+'\n';
    return result;
}
void snapshot(const char* stage,const char* detail) {
    const auto output=descriptor.load();
    if(output<0)return;
    try {
        std::string previous;int64_t changed;
        {std::lock_guard<std::mutex> lock(state_mutex);previous=last_stage;changed=last_change;}
        nlohmann::json row{{"schema","runtime-diagnostic-v1"},{"stage",stage},{"detail",detail?detail:""},
            {"monotonic_us",stamp()},{"pid",getpid()},{"tid",syscall(SYS_gettid)},
            {"actual_core",sched_getcpu()},{"last_checkpoint",previous},{"checkpoint_age_us",stamp()-changed},
            {"meminfo",read_proc("/proc/meminfo")},{"process_status",read_proc("/proc/self/status")},
            {"memory_pressure",read_proc("/proc/pressure/memory")},{"reclaim_counters",reclaim_counters()},
            {"cgroup",cgroup_snapshot()}};
        if(std::string(stage)=="HEARTBEAT") {
            row["smaps_rollup"]=read_proc("/proc/self/smaps_rollup");
            row["thread_waits"]=nlohmann::json::array();
            for(const auto& task:std::filesystem::directory_iterator("/proc/self/task")) {
                if(row["thread_waits"].size()>=64){row["thread_waits_truncated"]=true;break;}
                row["thread_waits"].push_back({{"tid",task.path().filename().string()},
                    {"comm",read_proc((task.path()/"comm").c_str())},{"wchan",read_proc((task.path()/"wchan").c_str())}});
            }
        }
        const auto encoded=row.dump()+'\n';
        const auto written=::write(output,encoded.data(),encoded.size());
        if(written!=static_cast<ssize_t>(encoded.size())) {
            const char message[]="DIAGNOSTIC_WRITE_FAILED\n";
            ::write(STDERR_FILENO,message,sizeof(message)-1);
        }
    } catch (...) {
        const char message[]="DIAGNOSTIC_SNAPSHOT_FAILED\n";
        ::write(STDERR_FILENO,message,sizeof(message)-1);
    }
}
}

extern "C" void hc_runtime_diagnostic(const char* stage,const char* detail) {
    if(descriptor.load()<0)return;
    try {
        {std::lock_guard<std::mutex> lock(state_mutex);last_stage=stage;last_change=stamp();}
        const std::string marker=std::string("DIAG ")+stage+" "+(detail?detail:"")+"\n";
        ::write(STDERR_FILENO,marker.data(),marker.size());
    } catch (...) { return; }
    snapshot(stage,detail);
}

extern "C" int hc_diagnostics_open(const char* path,int monitor_core) {
    std::lock_guard<std::mutex> lock(lifecycle);
    if(descriptor.load()>=0 || !path || monitor_core<0 || monitor_core>=CPU_SETSIZE)return -1;
    const auto output=::open(path,O_WRONLY|O_CREAT|O_EXCL|O_APPEND|O_CLOEXEC|O_NOFOLLOW,0600);
    if(output<0)return -1;
    descriptor.store(output);
    {std::lock_guard<std::mutex> state(state_mutex);stopping=false;last_stage="PROCESS_BEGIN";last_change=stamp();}
    hc_runtime_diagnostic("PROCESS_BEGIN","diagnostic checkpoints use direct writes, independent of TraceArchive; no per-row fsync");
    try {
        monitor=std::thread([monitor_core]{
            cpu_set_t affinity;CPU_ZERO(&affinity);CPU_SET(monitor_core,&affinity);
            if(pthread_setaffinity_np(pthread_self(),sizeof(affinity),&affinity)) {
                snapshot("MONITOR_AFFINITY_FAILED","diagnostics continue; inspect actual_core");
            }
            std::unique_lock<std::mutex> state(state_mutex);
            while(!wake.wait_for(state,std::chrono::seconds(2),[]{return stopping;})) {
                state.unlock();snapshot("HEARTBEAT","age over 10s means inspect checkpoint; not proof of deadlock");state.lock();
            }
        });
    }catch(...){descriptor.store(-1);::close(output);return -1;}
    return 0;
}

extern "C" void hc_diagnostics_close() {
    std::lock_guard<std::mutex> lock(lifecycle);
    if(descriptor.load()<0)return;
    hc_runtime_diagnostic("DIAGNOSTICS_CLOSE_BEGIN","monitor stop and final persistence; kernel IO may block");
    {std::lock_guard<std::mutex> state(state_mutex);stopping=true;}
    wake.notify_all();
    if(monitor.joinable())monitor.join();
    const auto output=descriptor.exchange(-1);
    ::fsync(output);::close(output);
}
