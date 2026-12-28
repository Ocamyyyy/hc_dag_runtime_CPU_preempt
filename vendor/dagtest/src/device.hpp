#include "bridge.h"
#include <icraft-xrt/core/session.h>
#include <icraft-xrt/dev/buyi_device.h>
#include <icraft-backends/buyibackend/buyibackend.h>
#include <icraft-xrt/dev/host_device.h>
#include <icraft-xir/utils/json.hpp>
#include <dlfcn.h>
#include <filesystem>
#include <fstream>
#include <vector>
#include <cstring>
#include <unistd.h>
#include <chrono>
#include <stdexcept>
using namespace icraft::xrt;
using namespace icraft::xir;
using json=nlohmann::json;
namespace fs=std::filesystem;
namespace {
struct Context {
 B1RuntimeIO io{};fs::path out;
 bool forward_active=false;std::chrono::steady_clock::time_point deadline;
 void check_deadline()const{if(forward_active&&std::chrono::steady_clock::now()>=deadline)throw std::runtime_error("B1 NPU register polling deadline exceeded");}
 void trace(const char *what,const json& j)const{std::string text=j.dump();io.trace(io.ctx,what,text.c_str());}
 void require(int rc,const char *what)const{if(rc)throw std::runtime_error(what);}
};
Context *active=nullptr;
/* Real Runtime device adapter: it delegates registers and PL memory to the C
 * B1 services. It does not use original AXI plugin's private udmabuf allocator,
 * change AI clock, infer IRQ numbers, or implement any CNN operation. */
class RegistersNode:public NodeBase<RegistersNode,RegRegionNode>{
 void init()override{} void deinit()override{}
 uint64_t read(uint64_t a,bool relative)const override{
  if(!relative)throw std::runtime_error("absolute Runtime register unsupported");
  active->check_deadline();uint32_t v=0;
  active->require(active->io.read32(active->io.ctx,a,&v),"B1 Runtime register read rejected; see C log");return v;
 }
 void write(uint64_t a,uint64_t v,bool relative)const override{
  if(!relative||v>UINT32_MAX)throw std::runtime_error("invalid Runtime register write");
  active->require(active->io.write32(active->io.ctx,a,(uint32_t)v),"B1 Runtime register write rejected; see C log");
 }
};
class Registers:public HandleBase<Registers,RegRegion,RegistersNode>{};
class MemoryNode:public NodeBase<MemoryNode,MemRegionNode>{
 void init()override{} void deinit()override{}
 void read(char *dst,const MemPtr &src,uint64_t n)const override{active->require(active->io.pl_read(active->io.ctx,src.addr(),dst,n),"CDMA PLDDR read failed");}
 void write(const MemPtr &dst,char *src,uint64_t n)const override{active->require(active->io.pl_write(active->io.ctx,dst.addr(),src,n),"CDMA upload/readback failed");}
 MemChunk malloc(uint64_t n,bool auto_free)const override{
  uint64_t a;active->require(active->io.pl_alloc(active->io.ctx,n,&a),"PLDDR allocator exhausted");
  return CreateMemChunk(MemPtr(a),n,GetRef<MemRegion>(this),[](const MemPtr&){},auto_free);
 }
 MemChunk malloc(MemPtr,uint64_t,FChunkDeleter,bool)const override{throw std::runtime_error("Runtime fixed-address allocation rejected; only owned allocator accepted");}
 void free(const MemPtr &)const override{} // monotonic exclusive extent, one model per invocation
 void memcpy(const MemPtr &dst,const MemPtr &src,uint64_t n)const override{std::vector<char> v(n);read(v.data(),src,n);write(dst,v.data(),n);}
};
class Memory:public HandleBase<Memory,MemRegion,MemoryNode>{};
class DeviceNodeB1:public NodeBase<DeviceNodeB1,BuyiDeviceNode>{
 public:
 void init()override{
  auto r=Registers::Init();auto m=Memory::Init();r._bindDevice(this);m._bindDevice(this);
  reg_regions["reg"]=r;mem_regions["plddr"]=m;
  default_reg_region=r;default_mem_region=m;rregion_names={"reg"};mregion_names={"plddr"};
  url="b1://real-mmio-cdma";protocol="b1";device="buyi";site="B1 static NPU";
  wait_time=active->io.timeout_ms;
  active->trace("RUNTIME_BASE_INIT_BEGIN",json::object());
  if(active->io.cold_core_init){
   active->trace("NPU_COLD_RESET_BEGIN",{{"method","original BuyiDeviceNode::reset(0)"},{"guard","fresh full BOOT and exact C sequence; no pending NPU"}});
   BuyiDeviceNode::reset(0);
   active->trace("NPU_COLD_RESET_END",{{"hardware_liveness_proven",false}});
  }
  BuyiDeviceNode::init();
  active->trace("RUNTIME_BASE_INIT_END",json::object());
 }
 void deinit()override{}
 void reset(int level)override{
  if(level!=1)throw std::runtime_error("B1 support/core/MMU reset forbidden in validation adapter");
  active->trace("RUNTIME_STATE_CLEAR",{{"level",1},{"meaning","host offset4 state clear; not full reset"}});
  BuyiDeviceNode::reset(1);
 }
 bool check(int)const override{return false;} // no fabricated AI clock/core PASS
 void showStatus(int)const override{}
};
class DeviceB1:public HandleBase<DeviceB1,BuyiDevice,DeviceNodeB1>{public:void initialize(){get_mutable()->init();}};
}
