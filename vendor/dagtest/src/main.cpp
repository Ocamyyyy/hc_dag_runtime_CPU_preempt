extern "C" {
#include "eo.h"
#include "dual_session.h"
}
#include "device.hpp"
#include "model.hpp"
#include <icraft-backends/hostbackend/backend.h>
#include <opencv2/opencv.hpp>
#include <iostream>
#include <algorithm>
using std::vector;
using std::string;
using Heads = std::array<vector<int8_t>,3>;
constexpr int bytes=640*640*4;
void require(bool ok,const string& what){if(!ok)throw std::runtime_error(what);}
double ms(uint64_t start){return (w3_ns()-start)*1e-6;}
void save(const string& path,const void* data,size_t length){
 std::ofstream f(path,std::ios::binary);
 f.write((const char*)data,length); f.close();require(bool(f),path);
}
void writeJson(const string& path,const json& obj){
 auto s=obj.dump(2)+"\n";save(path,s.data(),s.size());
}
struct Geometry { double ratio;int x,y; };
struct Frame {
 cv::Mat image;
 Geometry geo;
 vector<char> input;
 Heads heads;
 json timing=json::object();
 string name,path;
 Frame(int epoch,const string& out):input(bytes),name("test"+std::to_string(epoch)),path(out+"/"+name){
  for(int i=0;i<3;i++)heads[i].resize(side[i]*side[i]*32);
 }
 void prepare(Session& cpu, NetworkView& view){
  auto start=w3_ns();
  image=cv::imread(name+(name=="test1"?".png":".jpg"));
  require(!image.empty(),"image load");
  timing["image_read_ms"]=ms(start);
  start=w3_ns();
  double r=640./std::max(image.cols,image.rows);
  int w=std::lround(image.cols*r),h=std::lround(image.rows*r);
  geo={r,(640-w)/2,(640-h)/2};
  cv::Mat canvas(640,640,CV_8UC3,cv::Scalar::all(114)),rgb;
  cv::resize(image,canvas(cv::Rect(geo.x,geo.y,w,h)),{w,h},0,0,cv::INTER_LINEAR);
  cv::cvtColor(canvas,rgb,cv::COLOR_BGR2RGB);
  vector<float> pixels(640*640*3);
  for(size_t i=0;i<pixels.size();i++)pixels[i]=rgb.data[i]/255.f;
  auto chunk=HostDevice::Default().malloc(pixels.size()*sizeof(float));
  chunk.write(0,(char*)pixels.data(),pixels.size()*sizeof(float));
  Tensor t(view.inputs()[0]);t.setData(chunk).setReady(true);
  auto q=cpu.forward({t});
  require(q.size()==1&&q[0].dtype().bytes()==bytes,"Host Cast geometry");
  q[0].chunk().read(input.data(),q[0].offset(),bytes);
  timing["preprocess_ms"]=ms(start);
 }
};
struct Model {
 Context ctx;
 ManualNpuPolicy policy{};
 ManualNpuPolicy cold_policy{};
 DeviceB1 device;
 Session session;
 BuyiBackend backend;
 NetworkView view;
 Tensor input;
 MemChunk chunk;
 uint64_t offset=0;
 void init(Network& net,const char* out,json& report,bool soft=false){
  view=net.view(soft?2:3,soft?3:4);
  require(view->ops.size()==1&&view->ops[0]->op_id==(soft?526:op_id)&&view.inputs().size()==1&&view.outputs().size()==3,"HardOp view");
  auto admission=w3_ns();
  require(!eo_open(out,layers,&policy),"hardware admission or MMU baseline");
  report["hardware_admission_ms"]=ms(admission);
  auto apply=w3_ns();
  active=&ctx;ctx.io=policy.io;
  device=DeviceB1::Init();device.initialize();
  report["device_initialization_ms"]=ms(apply);
  cold_policy=policy;
  apply_view(soft?901120:bytes,report);
 }
 void attach(NetworkView selected,const DeviceB1 &shared_device,const ManualNpuPolicy &baseline,json &report,int expected_op,size_t input_bytes){
  view=selected;device=shared_device;
  require(view->ops.size()==1&&view->ops[0]->op_id==expected_op&&view.inputs().size()==1&&view.outputs().size()==3,
          "frozen shared HardOp view");
  require(!dual_policy_derive(&policy,&baseline),"derive second model policy without Device reset");
  active=&ctx;ctx.io=policy.io;
  apply_view(input_bytes,report);
 }
 void activate(){active=&ctx;ctx.io=policy.io;}
 void prepare_invocation(){
  activate();
  require(!dual_policy_begin(&policy),"snapshot first-use or resume consumed Session MMU state");
 }
 void apply_view(size_t input_bytes,json &report){
  auto apply=w3_ns();
  session=Session::Create<BuyiBackend>(view,{device});
  backend=session->backends.at(0).cast<BuyiBackend>();
  session.enableTimeProfile(true);session.apply();
  require(session.backendBindings().at(view->ops[0]->op_id).get()==backend.get(),"BUYI binding");
  for(auto& entry:backend->phy_segment_map){
   auto s=entry.second;
   auto l=backend->logic_segment_map.at(entry.first);
   require(policy.segments<31&&s->byte_size==l->byte_size&&s->phy_addr==s->memchunk->begin.addr()&&s->byte_size<=s->memchunk->byte_size,"segment ownership");
   policy.binding[policy.segments++]={l->logic_addr,s->phy_addr,s->byte_size};
   ctx.trace("SDK_SEGMENT",{{"logical",l->logic_addr},{"physical",s->phy_addr},{"bytes",s->byte_size}});
  }
  require(policy.segments==policy.range_count,"allocation count");
  auto vi=backend->forward_info->value_map.at(view.inputs()[0]->v_id);
  chunk=backend->phy_segment_map.at(vi->segment)->memchunk;
  offset=vi->phy_addr-chunk->begin.addr();
  require(vi->byte_size==input_bytes&&offset<=chunk->byte_size&&input_bytes<=chunk->byte_size-offset,"INPUT outside allocation");
  input=Tensor(view.inputs()[0]);input.setData(chunk,offset).setReady(true);
  report["device_apply_ms"]=ms(apply);
  ctx.trace("RUNTIME_APPLY_COMPLETE",{{"op",view->ops[0]->op_id},{"layers",layers},{"input",vi->phy_addr}});
 }
 void run(Frame& f,int epoch){
  auto& p=policy;
  require(!p.failed&&!eo_begin(epoch),"frame lease");
  if(epoch==2){
   require(p.submitted&&p.outputs_read&&p.count_reached,"incomplete prior frame");
   p.submitted=p.descriptor_step=p.count_reached=p.outputs_read=0;
   p.input_verified=p.clear_verified=p.run_base=p.run_size=0;
  }
  auto start=w3_ns();
  chunk.write(offset,f.input.data(),bytes);
  f.timing["upload_verified_ms"]=ms(start);
  start=w3_ns();
  vector<char> check(bytes);
  chunk.read(check.data(),offset,bytes);
  require(check==f.input,"PL input mismatch");
  ctx.trace("L6_INPUT_VERIFIED",{{"epoch",epoch}});
  f.timing["input_readback_ms"]=ms(start);
  start=w3_ns();
  for(int i=0;i<3;i++){
   require(view.outputs()[i]->v_id==ids[i],"head order");
   auto v=backend->forward_info->value_map.at(ids[i]);
   auto buf=backend->phy_segment_map.at(v->segment)->memchunk;
   auto pos=v->phy_addr-buf->begin.addr();
   require(v->byte_size==f.heads[i].size()&&pos<=buf->byte_size&&v->byte_size<=buf->byte_size-pos,"head bounds");
   vector<char> fill(v->byte_size,char(0x96));buf.write(pos,fill.data(),fill.size());
  }
  require(device.layerCount()==(epoch==1?0:layers),"prior layer count");
  device.reset(1);
  require(p.clear_verified&&device.layerCount()==0,"clear");
  f.timing["sentinel_clear_ms"]=ms(start);
  start=w3_ns();
  ctx.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);ctx.forward_active=true;
  auto outputs=session.forward({input});
  require(outputs.size()==3,"missing heads");
  for(auto& t:outputs)require(t.waitForReady(std::chrono::milliseconds(10000),std::chrono::milliseconds(1)),"tensor timeout");
  require(p.submitted&&device.layerCount()==layers,"RUN or layers");
  ctx.forward_active=false;
  f.timing["forward_ready_ms"]=ms(start);
  ctx.trace("NPU_OUTPUTS_READY",{{"layers",layers}});
  start=w3_ns();
  for(int i=0;i<3;i++){
   auto& t=outputs[i];auto& h=f.heads[i];
   auto v=backend->forward_info->value_map.at(ids[i]);
   require(t.dtype().bytes()==h.size()&&t.chunk()->begin.addr()+t.offset()==v->phy_addr,"output binding");
   t.chunk().read((char*)h.data(),t.offset(),h.size());
   require(!std::all_of(h.begin(),h.end(),[](int8_t x){return uint8_t(x)==0x96;}),"unchanged sentinel");
  }
  f.timing["output_read_ms"]=ms(start);
  ctx.trace("L6_OUTPUTS_CAPTURED",{{"epoch",epoch}});
  uint64_t ns=0;require(!eo_done(&ns),"CDMA completion");
  f.timing["run_ready_ms"]=ns*1e-6;
 }
};
#include "post.hpp"
#ifndef HC_EO_NODE_LIBRARY
int main(int argc,char** argv)try{
 if(argc!=3||string(argv[1])!="--fresh-try9-B")return 2;
 string out=argv[2];
 require(fs::create_directory(out),"output directory must be new");
 cv::setNumThreads(1);HostBackend::setThreadsNum(1);
 auto start=w3_ns();
 auto net=Network::CreateFromJsonFile("model.json");net.loadParamsFromFile("model.raw");
 auto pre=net.view(1,3);
 auto cpu=Session::Create<HostBackend>(pre,{HostDevice::Default()});cpu.apply();
 json report;
 report["load_cpu_init_ms"]=ms(start);start=w3_ns();
 Model model;model.init(net,argv[2],report);
 report["admission_and_apply_ms"]=ms(start);
 report["init_ms"]=double(report["device_apply_ms"])+double(report["load_cpu_init_ms"]);
 report["input_scale"]=input_scale;
 writeJson(out+"/init.json",report);
 for(int epoch=1;epoch<=2;epoch++){
  Frame f(epoch,out);
  f.prepare(cpu,pre);
  char actual[65];sha256_bytes(f.input.data(),bytes,actual);
  f.timing["input_sha256"]=actual;
  if(string(actual)!=input_sha[epoch-1]){
   save(f.path+".input.c4",f.input.data(),bytes);
   throw std::runtime_error("CPU input differs from Windows calibration");
  }
  model.run(f,epoch);
  bool pass=post(f);
  f.timing["phase"]=epoch==1?"cold_first":"resident";
  writeJson(f.path+".timing.json",f.timing);
  std::cout<<f.name<<" "<<f.timing.dump()<<std::endl;
  require(pass,"BY comparison failed");
 }
 return 0;
}catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<std::endl;return 1;}
#endif
