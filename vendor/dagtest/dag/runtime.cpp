#define IMAGEMAKE_NO_ENTRY
#include "../imagemake/main.cpp"
#include "adapter.hpp"
#include "api.h"
#include "runtime/runtime_diagnostics.h"
#include "io.h"
#include <mutex>
#include <bitset>
extern "C" void hc_cpu_checkpoint(void) __attribute__((weak));
static void cpu_boundary(){if(hc_cpu_checkpoint)hc_cpu_checkpoint();}
extern "C" {
#include "shared_device.h"
}
extern "C" int hc_experimental_eo_npu_window_begin(void);
extern "C" int hc_experimental_eo_output_begin(long long);

struct DagTask {
 DagTicket ticket=0;uint64_t job=0,generation=0;unsigned node=0;int backend=0,state=0;
 vector<unsigned char> rgb,wide,output,packet,response;
 vector<Box> boxes,kept;
 vector<DagDetection> detections;
 vector<DagNmsBox> integer;
 vector<uint32_t> expected_mask,actual_mask;
};
struct DagSources {
 string root;
 std::array<cv::Mat,2> images;
 std::array<vector<unsigned char>,2> ref_input,ref_rgb;
 std::array<std::array<vector<int8_t>,3>,2> ref_heads;
 std::array<unsigned char,256> host_q{};
 DagSources():root(fs::canonical(fs::current_path()).string()){
  cv::setNumThreads(1);
  json oracle;std::ifstream("imagemake/data/oracle.json")>>oracle;
  for(unsigned index=0;index<256;index++)host_q[index]=oracle.at("host_cast_u8").at(index).get<unsigned>();
  for(unsigned image=0;image<2;image++){
   string name="test"+std::to_string(image+1);images[image]=cv::imread(name+(image?".jpg":".png"));require(!images[image].empty(),"source load");
   ref_input[image]=readBytes("imagemake/data/"+name+".host-cast.c4",bytes);
   ref_rgb[image]=readBytes("imagemake/data/"+name+".rgb",640*640*3);
   for(unsigned head=0;head<3;head++){
    auto reference=readBytes(name+"."+std::to_string(head)+".f32",side[head]*side[head]*18*4);
    ref_heads[image][head].assign(side[head]*side[head]*32,0);
    for(unsigned channel=0;channel<18;channel++)for(int pixel=0;pixel<side[head]*side[head];pixel++){
     float value;memcpy(&value,reference.data()+4*(channel*side[head]*side[head]+pixel),4);
     ref_heads[image][head][pixel*32+channel]=std::lround(value/scales[head]);
    }
   }
  }
 }
};
static std::shared_ptr<const DagSources> dag_sources(){
 static const auto sources=std::make_shared<const DagSources>();
 require(sources->root==fs::canonical(fs::current_path()).string(),"immutable DAG source directory changed within process");
 return sources;
}
struct DagRuntime {
 string output,error,identity;bool hardware=false,has_npu=false,verify=true,warmup=false,light=false,fpga_valid=true;
 uint64_t job=0,generation=1,next_ticket=1;unsigned npu_epoch=0,nms_seq=0;
 bool heads_ready=false;
 bool input_ready=false;
 uint64_t model_select_ns=0;
 std::mutex resource;
 std::array<DagTask,3> tasks;
 vector<DagSample> samples;
 std::shared_ptr<const DagSources> sources;
 cv::Mat canvas,rgb;
 Frame frame{1,"unused"};
 vector<unsigned char> joined;
 vector<char> check;vector<unsigned char> sentinel;
 std::array<vector<float>,3> logits;
 vector<DagDetection> decoded;
 Model model;Network network;
 Model *soft_model=nullptr;Network soft_network;
 std::array<vector<int8_t>,3> soft_heads;
 unsigned soft_runs=0;
 uint64_t input_address=0;unsigned allocation_count=0;
 std::array<MemChunk,3> head_chunk;std::array<uint64_t,3> head_offset{};
 json init;
 DagRuntime():joined(bytes),check(bytes){
  samples.reserve(128);decoded.reserve(25200);sentinel.assign(204800,0x96);
  canvas.create(640,640,CV_8UC3);rgb.create(640,640,CV_8UC3);
  for(unsigned i=0;i<2;i++){
   auto &t=tasks[i];t.node=i;t.rgb.resize(640*320*3);t.wide.resize(IM_INPUT_BYTES);t.output.resize(IM_OUTPUT_BYTES);
  }
  tasks[2].node=2;tasks[2].boxes.reserve(25200);tasks[2].kept.reserve(25200);
  tasks[2].detections.reserve(25200);tasks[2].packet.reserve(24+12*DAG_NMS_MAX);
  tasks[2].response.reserve(1056);tasks[2].integer.reserve(DAG_NMS_MAX);
  tasks[2].expected_mask.reserve(256);tasks[2].actual_mask.reserve(256);
  for(unsigned i=0;i<3;i++)logits[i].resize(side[i]*side[i]*18);
 }
 void io_record(const char *node,const DagIoTotals& a,const DagIoTotals& b,const char *parent){
  auto add=[&](const char *name,uint64_t amount){record(node,DAG_FPGA,name,w3_ns(),0,parent);samples.back().duration_ns=amount;};
  add("cache_for_cpu",b.cache_cpu_ns-a.cache_cpu_ns);add("cache_for_device",b.cache_device_ns-a.cache_device_ns);
  add("mm2s_submit_wait_host",b.mm2s_host_ns-a.mm2s_host_ns);add("s2mm_submit_wait_host",b.s2mm_host_ns-a.s2mm_host_ns);
  add("cdma_ps_to_pl_command",b.cdma_up_ns-a.cdma_up_ns);add("cdma_pl_to_ps_command",b.cdma_down_ns-a.cdma_down_ns);
  add("optional_source_readback",b.source_verify_ns-a.source_verify_ns);
  add("optional_B_payload_scan",b.b_payload_verify_ns-a.b_payload_verify_ns);
 }
 void record(const char *node,int backend,const char *component,uint64_t begin,int additive=1,const char *parent=""){
  DagSample s{};s.job=job;s.duration_ns=w3_ns()-begin;s.additive=additive;
  const char *res=backend==DAG_CPU?"CPU":!strncmp(node,"ImageMake_",10)?"RP1":!strcmp(node,"NMS")?"RP0":!strcmp(node,"NPU")?"NPU":!strcmp(node,"Transfer")?"CDMA":"FPGA";
  snprintf(s.node,sizeof s.node,"%s",node);snprintf(s.resource,sizeof s.resource,"%s",res);
  snprintf(s.component,sizeof s.component,"%s",component);snprintf(s.parent,sizeof s.parent,"%s",parent);
  snprintf(s.phase,sizeof s.phase,"%s",warmup?"warmup":"sample");samples.push_back(s);
 }
 DagTask& task(DagTicket id){for(auto& t:tasks)if(t.ticket==id&&id)return t;throw std::runtime_error("stale or unknown ticket");}
 void source(unsigned index){
  require(index<2,"source index");heads_ready=false;frame.name="test"+std::to_string(index+1);frame.image=sources->images[index];
  double r=640./std::max(frame.image.cols,frame.image.rows);
  frame.geo={r,(640-int(std::lround(frame.image.cols*r)))/2,(640-int(std::lround(frame.image.rows*r)))/2};
 }
 void check_resident(){
  if(!has_npu)return;
  require(model.policy.range_count==allocation_count,"NPU allocation count changed");
  auto v=model.backend->forward_info->value_map.at(model.view.inputs()[0]->v_id);
  require(v->phy_addr==input_address&&model.chunk->begin.addr()+model.offset==input_address,"resident INPUT moved");
 }
 void transfer(const unsigned char *input,size_t n,bool probe){
  auto selecting=w3_ns();
  model.activate();
  require(has_npu&&input&&n==bytes,"NPU input geometry");check_resident();
  model.prepare_invocation();
  model_select_ns=w3_ns()-selecting;
  record("NPU",DAG_CPU,"model_select_prepare",selecting);
  if(!probe){
   auto control=w3_ns();require(!eo_begin(++npu_epoch),"NPU frame admission");
   record("Control",DAG_CPU,"lease_begin",control,0);
  }
  DagIoTotals before{},after{};dag_io_totals(&before);
  auto begin=w3_ns();model.chunk.write(model.offset,(char*)input,n);uint64_t elapsed=w3_ns()-begin;
  dag_io_totals(&after);
  record("Transfer",DAG_FPGA,"cdma_upload_verified",w3_ns());samples.back().duration_ns=elapsed-(after.source_verify_ns-before.source_verify_ns);
  if(verify){
   begin=w3_ns();model.chunk.read(check.data(),model.offset,n);
   require(!memcmp(check.data(),input,n),"NPU INPUT readback differs");
   record("Transfer",DAG_FPGA,"validation_input_readback",begin,0);
  }
  if(!probe){model.ctx.trace("L6_INPUT_VERIFIED",{{"job",job},{"basis","CDMA verified upload"}});input_ready=true;}
 }
 void run_npu(){
  model.ctx.trace("MODEL_SELECTED",{{"model","hard640"},{"Session_identity",(uintptr_t)model.session.get()},
                                   {"Device_identity",(uintptr_t)model.device.get()}});
  auto& p=model.policy;
  uint64_t begin=w3_ns();
  if(verify){
   for(unsigned i=0;i<3;i++)head_chunk[i].write(head_offset[i],(char*)sentinel.data(),frame.heads[i].size());
   record("NPU",DAG_FPGA,"validation_sentinel",begin,0);begin=w3_ns();
  }
  model.device.reset(1);require(p.clear_verified&&model.device.layerCount()==0,"fresh NPU clear failed");
  record("NPU",DAG_FPGA,"prepare_clear",begin);
  begin=w3_ns();
  model.ctx.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);model.ctx.forward_active=true;
  require(!hc_experimental_eo_npu_window_begin(),"experimental NPU/DPR API window admission failed");
  auto result=model.session.forward({model.input});require(result.size()==3,"missing NPU heads");
  for(auto& t:result)require(t.waitForReady(std::chrono::milliseconds(10000),std::chrono::milliseconds(1)),"NPU head timeout");
  require(p.submitted&&model.device.layerCount()==layers,"NPU RUN/layer count");model.ctx.forward_active=false;
  record("NPU",DAG_FPGA,"forward_ready",begin);
  model.ctx.trace("NPU_OUTPUTS_READY",{{"layers",layers}});
  auto reservation_begin=w3_ns();
  auto reservation_status=hc_experimental_eo_output_begin(10000000);
  record("NPU",DAG_CPU,"experimental_config_output_barrier",reservation_begin,0);
  require(!reservation_status,"experimental CONFIG wait/output ownership failed; no output CDMA attempted");
  begin=w3_ns();
  for(unsigned i=0;i<3;i++){
   require(result[i].dtype().bytes()==frame.heads[i].size()
       &&result[i].chunk()->begin.addr()+result[i].offset()==head_chunk[i]->begin.addr()+head_offset[i],"NPU head binding changed");
   result[i].chunk().read((char*)frame.heads[i].data(),result[i].offset(),frame.heads[i].size());
   require(!std::all_of(frame.heads[i].begin(),frame.heads[i].end(),[](int8_t v){return uint8_t(v)==0x96;}),"unchanged NPU sentinel");
  }
  record("NPU",DAG_FPGA,"output_return",begin);
  if(verify){
   begin=w3_ns();unsigned image=frame.name=="test1"?0:1;
   for(unsigned h=0;h<3;h++)for(int j=0;j<side[h]*side[h];j++)for(unsigned c=0;c<18;c++)
    require(frame.heads[h][32*j+c]==sources->ref_heads[image][h][32*j+c],"NPU head versus frozen BY INT8");
   record("NPU",DAG_CPU,"validation",begin,0);
  }
  model.ctx.trace("L6_OUTPUTS_CAPTURED",{{"job",job}});
  heads_ready=true;
  auto control=w3_ns();uint64_t run_ns;require(!eo_done(&run_ns),"NPU completion/lease");
  record("Control",DAG_CPU,"lease_trace_end",control,0);
  DagSample s{};s.job=job;s.duration_ns=run_ns;s.additive=0;
  snprintf(s.node,sizeof s.node,"NPU");snprintf(s.resource,sizeof s.resource,"NPU");
  snprintf(s.component,sizeof s.component,"run_to_layer_ready");snprintf(s.parent,sizeof s.parent,"forward_ready");
  snprintf(s.phase,sizeof s.phase,"%s",warmup?"warmup":"sample");samples.push_back(s);
 }
 void execute_image(DagTask& t){
  const char *node=t.node?"ImageMake_1":"ImageMake_0";
  if(t.backend==DAG_CPU){
   auto begin=w3_ns();
   for(size_t p=0;p<IM_PIXELS;p++){
    if(p%640==0)cpu_boundary();
    for(unsigned c=0;c<3;c++)t.output[4*p+c]=sources->host_q[t.rgb[3*p+c]];
    t.output[4*p+3]=0;
   }
   record(node,DAG_CPU,"host_cast_lookup",begin);
  }else{
   require(hardware&&fpga_valid,"FPGA ImageMake unavailable or invalidated");
   std::unique_lock<std::mutex> lock(resource,std::try_to_lock);require(lock.owns_lock(),"shared FPGA/DMA/Writer resource busy");
   auto begin=w3_ns();
   for(size_t p=0;p<IM_PIXELS;p++)for(unsigned c=0;c<4;c++){
    t.wide[p*8+c*2]=c<3?im_lut(t.rgb[p*3+c]):0;t.wide[p*8+c*2+1]=0;
   }
   record(node,DAG_CPU,"lut_pack_s16x4",begin);
   DagIoTotals io0{},io1{};dag_io_totals(&io0);
   ImageTiming timing{};require(!im_half(t.wide.data(),t.output.data(),&timing),"ImageMake half completion");dag_io_totals(&io1);
   auto add=[&](const char *name,uint64_t ns,int additive=1,const char *parent=""){
    record(node,DAG_FPGA,name,w3_ns(),additive,parent);samples.back().duration_ns=ns;
   };
   add("configure_route",timing.config_ns);
   add("stage_cache_sync",timing.stage_sync_ns-(io1.source_verify_ns-io0.source_verify_ns));
   add("stage_cache_sync_envelope",timing.stage_sync_ns,0,"stage_cache_sync");
   add("start_to_writer",timing.image_writer_ns);add("mm2s",timing.dma_ns,0,"start_to_writer");
   add("output_cache_read",timing.read_sync_ns-(io1.b_payload_verify_ns-io0.b_payload_verify_ns));
   add("output_cache_read_envelope",timing.read_sync_ns,0,"output_cache_read");
  }
  if(verify){
   auto begin=w3_ns();
   for(size_t p=0;p<IM_PIXELS;p++)for(unsigned c=0;c<4;c++)
    require(t.output[p*4+c]==(c<3?sources->host_q[t.rgb[p*3+c]]:0),"half output versus Host Cast");
   record(node,DAG_CPU,"validation",begin,0);
  }
 }
 void execute_nms(DagTask& t){
  if(t.backend==DAG_CPU){auto begin=w3_ns();dag::cpu_keep_into(t.boxes,t.kept);record("NMS",DAG_CPU,"float_nms",begin);}
  else if(t.boxes.empty()){
   t.kept.clear();record("NMS",DAG_FPGA,"empty_skipped",w3_ns(),0);
  }else{
   require(hardware&&fpga_valid,"FPGA NMS unavailable or invalidated");
   std::unique_lock<std::mutex> lock(resource,std::try_to_lock);require(lock.owns_lock(),"shared FPGA/DMA/Writer resource busy");
   auto begin=w3_ns();
   dag::integer_boxes_into(t.boxes,t.integer);t.packet.resize(24+12*t.boxes.size());t.response.resize(32+4*((t.boxes.size()+31)/32));
   nms_seq=dag_nms_next_sequence();
   require(nms_seq&&!dag_nms_encode(t.integer.data(),t.integer.size(),nms_seq,t.packet.data(),t.packet.size()),"NMS encode");
   record("NMS",DAG_CPU,"integer_pack",begin);
   DagIoTotals io0{},io1{};dag_io_totals(&io0);DagNmsTiming timing{};
   require(!dag_nms_run(t.packet.data(),t.packet.size(),t.response.data(),t.response.size(),&timing),"NMS hardware completion");
   dag_io_totals(&io1);
   auto add=[&](const char *name,uint64_t ns){record("NMS",DAG_FPGA,name,w3_ns());samples.back().duration_ns=ns;};
   if(timing.paired_handoff)add("paired_nms_image_handoff_envelope_not_pure_compute",timing.dma_compute_ns);
   else{
    add("arm_route",timing.arm_route_ns);add("stage_cache_sync",timing.stage_sync_ns-(io1.source_verify_ns-io0.source_verify_ns));
    add("dma_compute_envelope",timing.dma_compute_ns);add("output_cache_read",timing.output_sync_ns);
   }
   begin=w3_ns();t.actual_mask.resize((t.boxes.size()+31)/32);
   for(size_t i=0;i<t.actual_mask.size();i++)t.actual_mask[i]=dag_le32(t.response.data()+32+4*i);
   t.kept.clear();for(size_t i=0;i<t.boxes.size();i++)if(t.actual_mask[i/32]&(1u<<(i%32)))t.kept.push_back(t.boxes[i]);
   record("NMS",DAG_CPU,"mask_unpack",begin);
   if(verify){
    begin=w3_ns();t.expected_mask.resize(t.actual_mask.size());
    require(!dag_nms_oracle(t.integer.data(),t.integer.size(),t.expected_mask.data()),"NMS integer oracle");
    auto cpu=dag::cpu_keep(t.boxes);
    if(t.expected_mask!=t.actual_mask||!dag::same_boxes(t.kept,cpu)){
     string prefix=output+"/job-"+std::to_string(job)+".nms-failed";
     save(prefix+"-input.bin",t.packet.data(),t.packet.size());save(prefix+"-output.bin",t.response.data(),t.response.size());
     writeJson(prefix+".json",{{"candidates",dag::box_json(t.boxes)},{"cpu_float",dag::box_json(cpu)},
        {"fpga",dag::box_json(t.kept)},{"expected_integer_mask",t.expected_mask},{"actual_mask",t.actual_mask}});
    }
    require(t.expected_mask==t.actual_mask,"NMS integer hardware mask differs");
    require(dag::same_boxes(t.kept,cpu),"NMS FPGA mask differs from float CPU NMS");
    record("NMS",DAG_CPU,"validation",begin,0);
   }
  }
  t.detections.clear();for(const auto& b:t.kept)t.detections.push_back({(uint32_t)b.row,b.score,b.x,b.y,b.r,b.b});
 }
};

template<class F> static int call(DagRuntime *r,F f){
 if(!r)return -1;
 try{f();return 0;}catch(const std::exception&e){r->error=e.what();return -1;}
}
static DagRuntime *create_runtime(const DagConfig *cfg,const char *soft_json,const char *soft_raw,char *error,size_t cap){
 DagRuntime *r=nullptr;
 try{
  require(cfg&&cfg->output,"DAG config");r=new DagRuntime;r->output=cfg->output;
  require(fs::create_directory(r->output),"new output directory required");
  auto begin=w3_ns();
  r->sources=dag_sources();
  r->source(0);r->init["source_oracle_load_ms"]=ms(begin);r->hardware=cfg->hardware||cfg->npu;r->has_npu=cfg->npu;
  begin=w3_ns();
  if(r->has_npu){
   hc_runtime_diagnostic("HARD640_NETWORK_LOAD_BEGIN","");
   r->network=Network::CreateFromJsonFile("model.json");r->network.loadParamsFromFile("model.raw");
   hc_runtime_diagnostic("HARD640_NETWORK_LOAD_END","");
   if(soft_json&&soft_raw){
    hc_runtime_diagnostic("SOFT352_NETWORK_LOAD_BEGIN","");
    r->soft_network=Network::CreateFromJsonFile(soft_json);r->soft_network.loadParamsFromFile(soft_raw);
    hc_runtime_diagnostic("SOFT352_NETWORK_LOAD_END","");
    r->soft_model=new Model;
    hc_runtime_diagnostic("SOFT352_SESSION_APPLY_BEGIN","");
    r->soft_model->init(r->soft_network,r->output.c_str(),r->init,true);
    hc_runtime_diagnostic("SOFT352_SESSION_APPLY_END","");
    hc_runtime_diagnostic("HARD640_SESSION_APPLY_BEGIN","");
    r->model.attach(r->network.view(3,4),r->soft_model->device,r->soft_model->cold_policy,r->init,527,1638400);
    hc_runtime_diagnostic("HARD640_SESSION_APPLY_END","");
    for(const auto &hard:r->model.backend->phy_segment_map)for(const auto &soft:r->soft_model->backend->phy_segment_map)
     require(dual_ranges_disjoint(hard.second->phy_addr,hard.second->byte_size,soft.second->phy_addr,soft.second->byte_size),"two resident models overlap in PLDDR");
    const size_t expected[]={1351680,337920,84480};
    for(unsigned head=0;head<3;++head){require(r->soft_model->view.outputs()[head].storageBytes()==expected[head],"352 model head ABI");r->soft_heads[head].resize(expected[head]);}
    r->init["resident_models"]=2;r->init["device_initializations"]=1;r->init["session_apply_calls"]=2;
    r->init["352_session_identity"]=(uintptr_t)r->soft_model->session.get();
    r->init["640_session_identity"]=(uintptr_t)r->model.session.get();
    r->init["shared_device_identity"]=(uintptr_t)r->model.device.get();
   }else r->model.init(r->network,r->output.c_str(),r->init);
   r->allocation_count=r->model.policy.range_count;
   auto v=r->model.backend->forward_info->value_map.at(r->model.view.inputs()[0]->v_id);r->input_address=v->phy_addr;
   for(unsigned h=0;h<3;h++){
    auto info=r->model.backend->forward_info->value_map.at(ids[h]);
    r->head_chunk[h]=r->model.backend->phy_segment_map.at(info->segment)->memchunk;
    r->head_offset[h]=info->phy_addr-r->head_chunk[h]->begin.addr();
   }
  }else if(r->hardware){require(!eo_open(r->output.c_str(),layers,&r->model.policy),"hardware admission");}
  if(r->hardware)require(!im_enable()&&!dag_nms_init(),"ImageMake/NMS shared hardware init");
  r->init["device_model_init_ms"]=ms(begin);r->init["host_cast_executed"]=false;
  r->init["dpr_performed"]=false;r->init["dpr_ns"]=nullptr;r->init["resource_generation"]=r->generation;
  r->init["input_pl_byte"]=r->input_address;r->init["allocations"]=r->allocation_count;
  r->init["real_hardware"]=r->hardware&&r->model.policy.io.real_hardware;r->init["abi_version"]=DAG_ABI_VERSION;
  if(r->hardware){char live[2048];if(!dag_live_identity(live,sizeof live))r->init["live_identity"]=json::parse(live);}
  r->init["timing_contract"]="eo-resident-v1";
  r->identity=r->init.dump();writeJson(r->output+"/init.json",r->init);return r;
 }catch(const std::exception&e){
  if(error&&cap)snprintf(error,cap,"%s",e.what());
  if(r&&r->has_npu)r->fpga_valid=false;else delete r;
  return nullptr;
 }
}
extern "C" DagRuntime *dag_create(const DagConfig *cfg,char *error,size_t cap){return create_runtime(cfg,nullptr,nullptr,error,cap);}
extern "C" DagRuntime *dag_create_dual(const DagConfig *cfg,const char *soft_json,const char *soft_raw,char *error,size_t cap){
 if(!soft_json||!soft_raw){if(error&&cap)snprintf(error,cap,"both frozen model paths required");return nullptr;}
 return create_runtime(cfg,soft_json,soft_raw,error,cap);
}
extern "C" void dag_destroy(DagRuntime *r){delete r;}
extern "C" const char *dag_error(DagRuntime *r){return r?r->error.c_str():"invalid runtime";}
extern "C" int dag_job_begin(DagRuntime *r,uint64_t job,int verify,int warmup){return call(r,[&]{
 for(const auto& t:r->tasks)require(t.state!=DAG_PENDING&&t.state!=DAG_RUNNING,"unfinished task before next job");
 require(!r->input_ready||job==r->job,"unconsumed NPU input before a different job");
 r->job=job;r->verify=verify;r->warmup=warmup;r->samples.clear();r->frame.timing=json::object();
 r->heads_ready=false;
});}
extern "C" int dag_set_light(DagRuntime *r){return call(r,[&]{
 require(!r->light,"light mode already set");if(r->hardware)require(!dag_log_mode(1),"light log mode");r->light=true;
});}
extern "C" int dag_prepare(DagRuntime *r,unsigned image,const unsigned char **data,size_t *n){return call(r,[&]{
 require(data&&n,"prepare output pointers");
 r->source(image);auto begin=w3_ns();r->canvas.setTo(cv::Scalar::all(114));
 int w=std::lround(r->frame.image.cols*r->frame.geo.ratio),h=std::lround(r->frame.image.rows*r->frame.geo.ratio);
 cv::resize(r->frame.image,r->canvas(cv::Rect(r->frame.geo.x,r->frame.geo.y,w,h)),{w,h},0,0,cv::INTER_LINEAR);
 cpu_boundary();
 cv::cvtColor(r->canvas,r->rgb,cv::COLOR_BGR2RGB);r->record("Prepare",DAG_CPU,"letterbox_rgb",begin);
 cpu_boundary();
 if(r->verify){begin=w3_ns();require(!memcmp(r->rgb.data,r->sources->ref_rgb[image].data(),640*640*3),"Windows RGB differs");r->record("Prepare",DAG_CPU,"validation",begin,0);}
 *data=r->rgb.data;*n=640*640*3;
});}
extern "C" int dag_image_submit(DagRuntime *r,unsigned node,int backend,uint64_t job,const unsigned char *rgb,size_t n,DagTicket *ticket){return call(r,[&]{
 require(node<2&&(backend==0||backend==1)&&rgb&&n==640*320*3&&ticket&&job==r->job,"image node input/job contract");
 auto& t=r->tasks[node];require(t.state!=DAG_PENDING&&t.state!=DAG_RUNNING,"image slot busy");
 auto begin=w3_ns();memcpy(t.rgb.data(),rgb,n);r->record(node?"ImageMake_1":"ImageMake_0",DAG_CPU,"submit_copy",begin);
 t.ticket=r->next_ticket++;t.job=job;t.generation=r->generation;t.backend=backend;t.state=DAG_PENDING;*ticket=t.ticket;
});}
extern "C" int dag_nms_submit(DagRuntime *r,int backend,const DagDetection *d,size_t n,DagTicket *ticket){return call(r,[&]{
 require((backend==0||backend==1)&&n<=(backend==DAG_FPGA?DAG_NMS_MAX:25200)&&(!n||d)&&ticket,"NMS input/capacity contract");
 auto& t=r->tasks[2];require(t.state!=DAG_PENDING&&t.state!=DAG_RUNNING,"NMS slot busy");
 auto begin=w3_ns();t.boxes.clear();t.packet.clear();t.response.clear();std::bitset<25200> seen;
 for(size_t i=0;i<n;i++){
  require(d[i].row<25200&&!seen[d[i].row],"candidate row must be unique in 0..25199");seen[d[i].row]=true;
  require(std::isfinite(d[i].score)&&d[i].score>=.44f&&d[i].score<=1,"candidate confidence must be >=0.44");
  require(std::isfinite(d[i].x0)&&std::isfinite(d[i].y0)&&std::isfinite(d[i].x1)&&std::isfinite(d[i].y1)
      &&d[i].x0>=0&&d[i].y0>=0&&d[i].x1>=d[i].x0&&d[i].y1>=d[i].y0,"NMS float geometry");
  t.boxes.push_back({int(d[i].row),d[i].score,d[i].x0,d[i].y0,d[i].x1,d[i].y1});
 }
 std::stable_sort(t.boxes.begin(),t.boxes.end(),[](const Box&a,const Box&b){return a.score!=b.score?a.score>b.score:a.row<b.row;});
 r->record("NMS",DAG_CPU,"copy_stable_sort",begin);
 t.ticket=r->next_ticket++;t.job=r->job;t.generation=r->generation;t.backend=backend;t.state=DAG_PENDING;*ticket=t.ticket;
});}
extern "C" int dag_execute(DagRuntime *r,DagTicket id){return call(r,[&]{
 auto& t=r->task(id);require(t.state==DAG_PENDING,"task is not pending");
 require(t.backend==DAG_CPU||(r->fpga_valid&&t.generation==r->generation),"FPGA resource generation changed");
 t.state=DAG_RUNNING;
 DagIoTotals before{},after{};dag_io_totals(&before);
 try{if(t.node<2)r->execute_image(t);else r->execute_nms(t);t.state=DAG_DONE;}
 catch(...){t.state=DAG_FAILED;throw;}
 dag_io_totals(&after);if(t.backend==DAG_FPGA)r->io_record(t.node==0?"ImageMake_0":t.node==1?"ImageMake_1":"NMS",before,after,"driver_envelope");
});}
extern "C" int dag_poll(DagRuntime *r,DagTicket id,int *state){return call(r,[&]{require(state,"poll pointer");*state=r->task(id).state;});}
extern "C" int dag_output(DagRuntime *r,DagTicket id,const void **data,size_t *n){return call(r,[&]{
 auto& t=r->task(id);require(t.state==DAG_DONE&&data&&n,"output before completion");
 if(t.node<2){*data=t.output.data();*n=t.output.size();}else{*data=t.detections.data();*n=t.detections.size()*sizeof(DagDetection);}
});}
extern "C" int dag_join(DagRuntime *r,DagTicket a,DagTicket b,const unsigned char **data,size_t *n){return call(r,[&]{
 require(data&&n,"join output pointers");
 auto& x=r->task(a);auto& y=r->task(b);
 require(x.node==0&&y.node==1&&x.state==DAG_DONE&&y.state==DAG_DONE&&x.job==y.job&&x.job==r->job,"join requires both independent halves from same job");
 auto begin=w3_ns();memcpy(r->joined.data(),x.output.data(),IM_OUTPUT_BYTES);memcpy(r->joined.data()+IM_OUTPUT_BYTES,y.output.data(),IM_OUTPUT_BYTES);
 memcpy(r->frame.input.data(),r->joined.data(),bytes);r->record("Stitch",DAG_CPU,"join_copy",begin);
 if(r->verify){begin=w3_ns();auto image=r->frame.name=="test1"?0:1;require(r->joined==r->sources->ref_input[image],"full C4 versus Host Cast");r->record("Stitch",DAG_CPU,"validation",begin,0);}
 *data=r->joined.data();*n=bytes;
});}
extern "C" int dag_join_actual_halves(DagRuntime *r,const void *upper,size_t upper_bytes,const void *lower,size_t lower_bytes,const unsigned char **data,size_t *n){return call(r,[&]{
 require(!r->hardware&&upper&&lower&&data&&n&&upper_bytes==IM_OUTPUT_BYTES&&lower_bytes==IM_OUTPUT_BYTES,"actual half Buffer extents");
 auto begin=w3_ns();
 memcpy(r->joined.data(),upper,IM_OUTPUT_BYTES);cpu_boundary();
 memcpy(r->joined.data()+IM_OUTPUT_BYTES,lower,IM_OUTPUT_BYTES);cpu_boundary();
 memcpy(r->frame.input.data(),r->joined.data(),bytes);r->record("Stitch",DAG_CPU,"join_copy",begin);
 *data=r->joined.data();*n=bytes;
});}
extern "C" int dag_shared_hard_image(DagRuntime *r,unsigned half,const void *input,size_t input_bytes,void *output,size_t output_bytes){
 if(!r||!r->hardware||!output||output_bytes!=IM_OUTPUT_BYTES)return -1;
 DagTicket ticket=0;const void *data=nullptr;size_t count=0;
 if(dag_image_submit(r,half,DAG_FPGA,r->job,(const unsigned char*)input,input_bytes,&ticket)||
    dag_execute(r,ticket)||dag_output(r,ticket,&data,&count)||count!=output_bytes)return -1;
 memcpy(output,data,count);return 0;
}
extern "C" int dag_upload_input(DagRuntime *r,const unsigned char *data,size_t n){return call(r,[&]{
 require(r->fpga_valid,"hardware invalidated");std::unique_lock<std::mutex> lock(r->resource,std::try_to_lock);require(lock.owns_lock(),"shared hardware busy");
 require(!r->input_ready,"previous uploaded input is not consumed");
 DagIoTotals before{},after{};dag_io_totals(&before);
 r->transfer(data,n,false);dag_io_totals(&after);r->io_record("Transfer",before,after,"input_transfer_envelope");
});}
extern "C" int dag_run_npu(DagRuntime *r){return call(r,[&]{
 r->model.activate();
 require(r->fpga_valid&&r->input_ready,"NPU requires completed input transfer");
 std::unique_lock<std::mutex> lock(r->resource,std::try_to_lock);require(lock.owns_lock(),"shared hardware busy");
 DagIoTotals before{},after{};dag_io_totals(&before);r->run_npu();r->input_ready=false;r->check_resident();
 dag_io_totals(&after);r->io_record("NPU",before,after,"NPU_output_envelope");
});}
extern "C" int dag_soft_npu(DagRuntime *r,const void *input,size_t input_bytes,const int8_t **heads,size_t sizes[3]){return call(r,[&]{
 require(r->soft_model&&!r->input_ready&&input&&input_bytes==901120&&heads&&sizes,"Soft model input/lease contract");
 std::unique_lock<std::mutex> lock(r->resource,std::try_to_lock);require(lock.owns_lock(),"shared device busy");
 r->samples.clear();
 auto selecting=w3_ns();auto &model=*r->soft_model;model.prepare_invocation();r->model_select_ns=w3_ns()-selecting;
 r->record("NPU",DAG_CPU,"model_select_prepare",selecting);
 model.ctx.trace("MODEL_SELECTED",{{"model","soft352"},{"Session_identity",(uintptr_t)model.session.get()},
                                  {"Device_identity",(uintptr_t)model.device.get()},{"prior_invocations",r->soft_runs}});
 auto lease_begin=w3_ns();require(!eo_begin(++r->npu_epoch),"Soft inference epoch");
 r->record("Control",DAG_CPU,"lease_begin",lease_begin,0);
 auto component_start=w3_ns();model.chunk.write(model.offset,(char*)input,input_bytes);
 r->record("NPU",DAG_FPGA,"input_upload_verified",component_start);
 component_start=w3_ns();vector<char> observed(input_bytes);model.chunk.read(observed.data(),model.offset,observed.size());
 r->record("NPU",DAG_FPGA,"input_readback",component_start);
 require(!memcmp(observed.data(),input,input_bytes),"Soft INPUT readback");
 model.ctx.trace("L6_INPUT_VERIFIED",{{"model","352"},{"epoch",r->npu_epoch}});
 component_start=w3_ns();model.device.reset(1);require(model.policy.clear_verified&&model.device.layerCount()==0,"Soft clear acknowledgement");
 r->record("NPU",DAG_FPGA,"prepare_clear",component_start);component_start=w3_ns();
 model.ctx.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10);model.ctx.forward_active=true;
 require(!hc_experimental_eo_npu_window_begin(),"Soft NPU API window");
 auto tensors=model.session.forward({model.input});require(tensors.size()==3,"Soft real heads");
 for(auto &tensor:tensors)require(tensor.waitForReady(std::chrono::milliseconds(10000),std::chrono::milliseconds(1)),"Soft NPU timeout");
 require(model.policy.submitted&&model.device.layerCount()==72,"Soft actual RUN/layer completion");model.ctx.forward_active=false;
 r->record("NPU",DAG_FPGA,"forward_ready",component_start);
 model.ctx.trace("NPU_OUTPUTS_READY",{{"model","352"},{"epoch",r->npu_epoch}});
 component_start=w3_ns();require(!hc_experimental_eo_output_begin(10000000),"Soft configuration/output ownership barrier");
 r->record("NPU",DAG_CPU,"output_ownership_barrier",component_start);component_start=w3_ns();
 for(unsigned head=0;head<3;++head){
  auto expected=model.backend->forward_info->value_map.at(model.view.outputs()[head]->v_id);
  require(tensors[head].dtype().bytes()==r->soft_heads[head].size()&&tensors[head].chunk()->begin.addr()+tensors[head].offset()==expected->phy_addr,"Soft head address/extent");
  tensors[head].chunk().read((char*)r->soft_heads[head].data(),tensors[head].offset(),r->soft_heads[head].size());
  heads[head]=r->soft_heads[head].data();sizes[head]=r->soft_heads[head].size();
 }
 model.ctx.trace("L6_OUTPUTS_CAPTURED",{{"model","352"},{"epoch",r->npu_epoch}});
 r->record("NPU",DAG_FPGA,"output_return",component_start);
 auto lease_end=w3_ns();uint64_t run_ns=0;require(!eo_done(&run_ns),"Soft full API/CDMA completion");
 r->record("Control",DAG_CPU,"lease_trace_end",lease_end,0);
 r->record("NPU",DAG_FPGA,"run_to_layer_ready",w3_ns(),0,"forward_ready");
 r->samples.back().duration_ns=run_ns;++r->soft_runs;
});}
extern "C" int dag_npu(DagRuntime *r,const unsigned char *data,size_t n){if(dag_upload_input(r,data,n))return -1;return dag_run_npu(r);}
extern "C" int dag_transfer_probe(DagRuntime *r,const unsigned char *data,size_t n){return call(r,[&]{
 require(r->fpga_valid,"hardware invalidated");std::unique_lock<std::mutex> lock(r->resource,std::try_to_lock);require(lock.owns_lock(),"shared hardware busy");
 require(!r->input_ready,"cannot overwrite pending NPU input");
 DagIoTotals before{},after{};dag_io_totals(&before);r->transfer(data,n,true);dag_io_totals(&after);r->io_record("Transfer",before,after,"transfer_envelope");
});}
extern "C" int dag_reference_input(DagRuntime *r,unsigned i,const unsigned char **data,size_t *n){return call(r,[&]{require(data&&n,"reference output pointers");r->source(i);*data=r->sources->ref_input[i].data();*n=bytes;memcpy(r->frame.input.data(),*data,bytes);});}
extern "C" int dag_reference_heads(DagRuntime *r,unsigned i){return call(r,[&]{r->source(i);for(unsigned h=0;h<3;h++)r->frame.heads[h]=r->sources->ref_heads[i][h];r->heads_ready=true;});}
extern "C" int dag_decode(DagRuntime *r,const DagDetection **d,size_t *n){return call(r,[&]{
 require(d&&n,"decode output pointers");
 require(r->heads_ready,"Decode requires completed NPU heads or explicit reference-head setup");
 auto begin=w3_ns();for(unsigned h=0;h<3;h++){
  int count=side[h]*side[h];for(int c=0;c<18;c++)for(int j=0;j<count;j++)r->logits[h][c*count+j]=r->frame.heads[h][32*j+c]*scales[h];
  cpu_boundary();
 }
 r->record("Decode",DAG_CPU,"dequant",begin);begin=w3_ns();
 r->decoded.clear();unsigned row=0;
 for(unsigned h=0;h<3;h++){
  int side_length=side[h];
  for(unsigned a=0;a<3;a++)for(int j=0;j<side_length*side_length;j++,row++){
   if(j%side_length==0)cpu_boundary();
   auto prob=[&](int k){return sigmoid(r->logits[h][(6*a+k)*side_length*side_length+j]);};
   float score=prob(4)*prob(5);if(score<.44f)continue;
   float x=(2*prob(0)+(j%side_length-.5f))*(640/side_length);
   float y=(2*prob(1)+(j/side_length-.5f))*(640/side_length);
   float w=2*prob(2),height=2*prob(3);
   double dx=w*w*anchors[h*6+a*2]*.5,dy=height*height*anchors[h*6+a*2+1]*.5;
   auto X=[&](double v){return std::clamp((v-r->frame.geo.x)/r->frame.geo.ratio,0.,double(r->frame.image.cols));};
   auto Y=[&](double v){return std::clamp((v-r->frame.geo.y)/r->frame.geo.ratio,0.,double(r->frame.image.rows));};
   r->decoded.push_back({row,score,X(x-dx),Y(y-dy),X(x+dx),Y(y+dy)});
  }
 }
 r->record("Decode",DAG_CPU,"decode_filter_044",begin);*d=r->decoded.data();*n=r->decoded.size();
});}
extern "C" int dag_heads(DagRuntime *r,const int8_t **heads,size_t sizes[3]){return call(r,[&]{
 require(r->heads_ready&&heads&&sizes,"completed heads required");
 for(unsigned h=0;h<3;h++){heads[h]=r->frame.heads[h].data();sizes[h]=r->frame.heads[h].size();}
});}
extern "C" uint64_t dag_model_select_ns(DagRuntime *runtime){return runtime?runtime->model_select_ns:0;}
extern "C" int dag_bind_actual_heads(DagRuntime *runtime,const int8_t *const heads[3],const size_t sizes[3]){return call(runtime,[&]{
 require(!runtime->hardware&&heads&&sizes,"actual PS heads may bind only to a CPU context");
 for(unsigned head=0;head<3;++head){
  require(heads[head]&&sizes[head]==runtime->frame.heads[head].size(),"actual head extent");
  memcpy(runtime->frame.heads[head].data(),heads[head],sizes[head]);cpu_boundary();
 }
 runtime->heads_ready=true;
});}
extern "C" int dag_shared_soft_image(DagRuntime *runtime,const void *input,size_t input_bytes,void *output,size_t output_bytes){return call(runtime,[&]{
 require(runtime->hardware&&input&&output&&input_bytes==1802240&&output_bytes==901120,"352 ImageMake geometry");
 ImageTiming timing{};require(!im_soft((const unsigned char*)input,(unsigned char*)output,&timing),"352 ImageMake actual Writer/cache completion");
});}
extern "C" int dag_shared_hard_nms(DagRuntime *runtime,const DagDetection *input,size_t count,const DagDetection **output,size_t *remaining){
 if(!output||!remaining||!count)return -1;
 DagTicket ticket=0;const void *data=nullptr;size_t bytes=0;
 if(dag_nms_submit(runtime,DAG_FPGA,input,count,&ticket)||dag_execute(runtime,ticket)||dag_output(runtime,ticket,&data,&bytes))return -1;
 *output=(const DagDetection*)data;*remaining=bytes/sizeof(DagDetection);return 0;
}
extern "C" int dag_validate_save(DagRuntime *r,DagTicket id,const char *prefix){return call(r,[&]{
 require(prefix,"artifact prefix");
 auto& t=r->task(id);require(t.node==2&&t.state==DAG_DONE,"finished NMS needed");
 if(r->verify){
  auto begin=w3_ns();r->frame.path=prefix;auto original=r->frame.image;r->frame.image=original.clone();
  bool pass=post(r->frame);r->frame.image=original;require(pass,"frozen BY heads/CPU detections differ");
  r->record("Validation",DAG_CPU,"golden_and_artifacts",begin,0);
  cv::Mat picture=original.clone();
  for(const auto& b:t.kept){cv::rectangle(picture,{cvRound(b.x),cvRound(b.y)},{cvRound(b.r),cvRound(b.b)},{0,255,255},2);cv::putText(picture,cv::format("ship %.2f",b.score),{cvRound(b.x),std::max(15,cvRound(b.y)-3)},cv::FONT_HERSHEY_SIMPLEX,.46,{0,255,255},1,cv::LINE_AA);}
  require(cv::imwrite(string(prefix)+".dag.png",picture),"DAG output image");
  for(unsigned h=0;h<2;h++){
   auto& half=r->tasks[h];save(string(prefix)+".half"+std::to_string(h)+".c4",half.output.data(),half.output.size());
  }
  if(t.backend==DAG_FPGA&&!t.packet.empty()){
   save(string(prefix)+".nms-input.bin",t.packet.data(),t.packet.size());save(string(prefix)+".nms-output.bin",t.response.data(),t.response.size());
  }
  writeJson(string(prefix)+".candidates.json",dag::box_json(t.boxes));
 }
 writeJson(string(prefix)+".dag.json",{{"job",r->job},{"nms_backend",t.backend==DAG_CPU?"CPU":"FPGA"},
   {"candidates",t.boxes.size()},{"detections",dag::box_json(t.kept)},{"verified",r->verify},{"q15",DAG_NMS_Q15},
   {"generation",r->generation},{"input_pl_byte",r->input_address},{"allocations",r->allocation_count},
   {"confidence",.44},{"cpu_iou",.45},{"fpga_iou_q15",DAG_NMS_Q15},
   {"integer_coordinates","original image pixels: floor lower, ceil upper"},{"sort","score descending, row ascending for ties"}});
});}
extern "C" int dag_samples(DagRuntime *r,const DagSample **s,size_t *n){return call(r,[&]{require(s&&n,"sample output pointers");*s=r->samples.data();*n=r->samples.size();});}
extern "C" int dag_identity_json(DagRuntime *r,const char **s){return call(r,[&]{require(s,"identity output pointer");*s=r->identity.c_str();});}
extern "C" int dag_reconfigure(DagRuntime *r,unsigned rp,const char *firmware,DagDprTiming *timing){return call(r,[&]{
 require(rp<2&&firmware&&timing&&r->hardware&&!r->has_npu,"DPR requires pre-NPU runtime");
 std::unique_lock<std::mutex> lock(r->resource,std::try_to_lock);require(lock.owns_lock(),"DPR resource busy");
 for(const auto& t:r->tasks)require(t.state!=DAG_RUNNING,"running task before DPR");
 for(auto& t:r->tasks)if(t.backend==DAG_FPGA&&t.state==DAG_PENDING)t.state=DAG_FAILED;
 r->fpga_valid=false;
 if(r->light)require(!dag_log_mode(0),"DPR full control evidence mode");
 require(!dag_dpr_load(rp,firmware,timing),"DPR/restore failed; retain buffers, no retry");
 if(r->light)require(!dag_log_mode(1),"restore light node timing mode");
 r->generation++;r->fpga_valid=true;
 r->init["resource_generation"]=r->generation;
 char live[2048];require(!dag_live_identity(live,sizeof live),"post-DPR identity");
 r->init["live_identity"]=json::parse(live);r->identity=r->init.dump();
});}
extern "C" int dag_validate_task(DagRuntime *r,DagTicket id){return call(r,[&]{
 auto& t=r->task(id);require(t.state==DAG_DONE,"validate requires completed task");
 if(t.node<2){
  for(size_t p=0;p<IM_PIXELS;p++)for(unsigned c=0;c<4;c++)
   require(t.output[4*p+c]==(c<3?r->sources->host_q[t.rgb[3*p+c]]:0),"independent half Host Cast mismatch");
  unsigned image=r->frame.name=="test1"?0:1;
  require(!memcmp(t.output.data(),r->sources->ref_input[image].data()+t.node*IM_OUTPUT_BYTES,IM_OUTPUT_BYTES),"independent half golden mismatch");
 }else{
  require(dag::same_boxes(t.kept,dag::cpu_keep(t.boxes)),"independent NMS CPU golden mismatch");
 }
});}
extern "C" int dag_save_task(DagRuntime *r,DagTicket id,const char *prefix){return call(r,[&]{
 require(prefix,"task artifact prefix");auto& t=r->task(id);require(t.state==DAG_DONE,"completed task required");
 if(t.node<2)save(string(prefix)+".c4",t.output.data(),t.output.size());
 else{
  writeJson(string(prefix)+".candidates.json",dag::box_json(t.boxes));
  writeJson(string(prefix)+".detections.json",dag::box_json(t.kept));
  if(!t.packet.empty()){save(string(prefix)+".nms-input.bin",t.packet.data(),t.packet.size());save(string(prefix)+".nms-output.bin",t.response.data(),t.response.size());}
 }
});}
extern "C" int dag_invalidate_fpga(DagRuntime *r){return call(r,[&]{
 std::unique_lock<std::mutex> lock(r->resource,std::try_to_lock);require(lock.owns_lock(),"resource active before DPR");
 for(const auto& t:r->tasks)require(t.state!=DAG_RUNNING,"active task before DPR");
 for(auto& t:r->tasks)if(t.backend==DAG_FPGA&&t.state==DAG_PENDING)t.state=DAG_FAILED;
 r->fpga_valid=false;r->generation++;
});}
