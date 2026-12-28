/* Reuse the frozen CPU baseline's SDK binding and postprocessor unchanged.
 * Only this executable calls the alternate ImageMake preparation path.
 */
#define main dagtest_cpu_baseline_entry
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsubobject-linkage"
#include "../src/main.cpp"
#pragma GCC diagnostic pop
#undef main
extern "C" {
#include "image_hw.h"
}

static vector<unsigned char> readBytes(const string& name,size_t size) {
 vector<unsigned char> data(size);
 std::ifstream f(name,std::ios::binary);
 require(bool(f.read((char*)data.data(),size))&&f.peek()==EOF,"input size "+name);
 return data;
}
static json compareTensor(const vector<unsigned char>& actual,const vector<unsigned char>& ref) {
 require(actual.size()==ref.size(),"tensor length");
 size_t mismatches=0,first=actual.size();int maxError=0;
 std::array<size_t,4> lanes{};
 for(size_t i=0;i<actual.size();i++)if(actual[i]!=ref[i]) {
  if(first==actual.size())first=i;
  mismatches++;lanes[i%4]++;
  maxError=std::max(maxError,std::abs(int(int8_t(actual[i]))-int(int8_t(ref[i]))));
 }
 char hash[65];sha256_bytes(actual.data(),actual.size(),hash);
 return { {"bytes",actual.size()},{"mismatches",mismatches},{"lane_mismatches",lanes},
          {"first_mismatch",first==actual.size()?json(nullptr):json(first)},
          {"max_abs_int8_error",maxError},{"sha256",hash},{"equal",mismatches==0} };
}

static void prepareImage(Frame& f,bool lut) {
 auto begin=w3_ns();
 f.image=cv::imread(f.name+(f.name=="test1"?".png":".jpg"));
 require(!f.image.empty(),"ImageMake source image");
 f.timing["image_read_ms"]=ms(begin);begin=w3_ns();
 double ratio=640./std::max(f.image.cols,f.image.rows);
 int w=std::lround(f.image.cols*ratio),h=std::lround(f.image.rows*ratio);
 f.geo={ratio,(640-w)/2,(640-h)/2};
 cv::Mat canvas(640,640,CV_8UC3,cv::Scalar::all(114)),rgb;
 cv::resize(f.image,canvas(cv::Rect(f.geo.x,f.geo.y,w,h)),{w,h},0,0,cv::INTER_LINEAR);
 cv::cvtColor(canvas,rgb,cv::COLOR_BGR2RGB);
 f.timing["letterbox_rgb_ms"]=ms(begin);
 save(f.path+".letterbox.rgb",rgb.data,640*640*3);
 require(cv::imwrite(f.path+".letterbox.png",canvas),"letterbox PNG");
 auto rgbGolden=readBytes("imagemake/data/"+f.name+".rgb",640*640*3);
 require(std::equal(rgbGolden.begin(),rgbGolden.end(),rgb.data),"letterbox differs from Windows RGB");
 vector<unsigned char> full(bytes),q10Expected(bytes);
 json halves=json::array();
 double pack_ms=0,image_ms=0,dma_ms=0,config_ms=0,sync_ms=0,read_ms=0,copy_ms=0;
 for(unsigned half=0;half<2;half++) {
  vector<unsigned char> wide(IM_INPUT_BYTES),part(IM_OUTPUT_BYTES),expected(IM_OUTPUT_BYTES);
  begin=w3_ns();
  size_t changed=0;
  for(size_t p=0;p<IM_PIXELS;p++)for(unsigned lane=0;lane<4;lane++) {
   unsigned raw=lane<3?rgb.data[3*(half*IM_PIXELS+p)+lane]:0;
   unsigned value=lut?im_lut(raw):raw;
   changed+=value!=raw;
   wide[8*p+2*lane]=value;wide[8*p+2*lane+1]=0;
   expected[4*p+lane]=im_q10(value);
  }
  double packing=ms(begin);pack_ms+=packing;
  string prefix=f.path+".half"+std::to_string(half);
  save(prefix+".input.s16x4",wide.data(),wide.size());
  ImageTiming t{};
  require(!im_half(wide.data(),part.data(),&t),"ImageMake half task completion");
  save(prefix+".output.c4",part.data(),part.size());
  auto numeric=compareTensor(part,expected);
  json record={{"half",half},{"row_begin",half*320},{"row_end",(half+1)*320},
     {"task",t.task},{"lut_changed_lanes",changed},{"q10_compare",numeric},
     {"config_ms",t.config_ns*1e-6},{"pack_reference_ms",packing},
     {"stage_sync_ms",t.stage_sync_ns*1e-6},{"dma_mm2s_ms",t.dma_ns*1e-6},
     {"imagemake_writer_ms",t.image_writer_ns*1e-6},{"output_sync_read_ms",t.read_sync_ns*1e-6},
     {"CC_before",t.before_accepted},{"D0_before",t.before_done},
     {"snapshot",vector<uint32_t>(t.status,t.status+10)}};
  writeJson(prefix+".json",record);
  require(numeric["equal"].get<bool>(),"ImageMake half differs from Q10 software oracle");
  begin=w3_ns();
  std::copy(part.begin(),part.end(),full.begin()+half*IM_OUTPUT_BYTES);
  std::copy(expected.begin(),expected.end(),q10Expected.begin()+half*IM_OUTPUT_BYTES);
  copy_ms+=ms(begin);
  image_ms+=t.image_writer_ns*1e-6;dma_ms+=t.dma_ns*1e-6;
  config_ms+=t.config_ns*1e-6;sync_ms+=t.stage_sync_ns*1e-6;read_ms+=t.read_sync_ns*1e-6;
  halves.push_back(record);
 }
 auto golden=readBytes("imagemake/data/"+f.name+".host-cast.c4",bytes);
 char goldenHash[65];sha256_bytes(golden.data(),bytes,goldenHash);
 require(string(goldenHash)==input_sha[f.name=="test1"?0:1],"Windows Cast oracle SHA mismatch");
 auto comparison=compareTensor(full,golden);
 json report={{"mode",lut?"lut":"plain"},{"halves",halves},
              {"windows_host_cast",comparison},{"software_q10",compareTensor(full,q10Expected)}};
 writeJson(f.path+".imagemake.json",report);
 save(f.path+".stitched.c4",full.data(),full.size());
 require(!lut||comparison["equal"].get<bool>(),"LUT tensor differs from Windows Host Cast");
 std::memcpy(f.input.data(),full.data(),bytes);
 f.timing["input_sha256"]=comparison["sha256"];
 f.timing["host_cast_mismatches"]=comparison["mismatches"];
 f.timing["pack_reference_ms"]=pack_ms;f.timing["stitch_ms"]=copy_ms;
 f.timing["cpu_prepare_measured_ms"]=f.timing["letterbox_rgb_ms"].get<double>()+pack_ms+copy_ms;
 f.timing["imagemake_writer_ms"]=image_ms;f.timing["dma_mm2s_ms"]=dma_ms;
 f.timing["imagemake_config_ms"]=config_ms;f.timing["imagemake_stage_sync_ms"]=sync_ms;
 f.timing["imagemake_output_sync_read_ms"]=read_ms;
}

#ifndef IMAGEMAKE_NO_ENTRY
int main(int argc,char** argv)try {
 if(argc!=4||string(argv[1])!="--fresh-try9-B"||(string(argv[2])!="plain"&&string(argv[2])!="lut"))return 2;
 bool lut=string(argv[2])=="lut";string out=argv[3];
 require(fs::create_directory(out),"ImageMake output directory must be new");
 cv::setNumThreads(1);
 auto begin=w3_ns();
 auto net=Network::CreateFromJsonFile("model.json");net.loadParamsFromFile("model.raw");
 json report={{"mode",argv[2]},{"host_cast_executed",false},{"load_ms",ms(begin)}};
 Model model;model.init(net,out.c_str(),report);
 begin=w3_ns();require(!im_enable(),"ImageMake cold initialize");
 report["imagemake_init_ms"]=ms(begin);writeJson(out+"/init.json",report);
 for(int epoch=1;epoch<=2;epoch++) {
  Frame f(epoch,out);prepareImage(f,lut);
  uint64_t up0,read0,up1,read1;
  require(!im_cdma_totals(&up0,&read0),"CDMA initial totals");
  model.run(f,epoch); // Existing bound INT8 MemChunk -> verified CDMA -> HardOp.
  require(!im_cdma_totals(&up1,&read1),"CDMA final totals");
  f.timing["cdma_ps_to_pl_ms"]=(up1-up0)*1e-6;
  f.timing["cdma_pl_to_ps_ms"]=(read1-read0)*1e-6;
  bool numeric=post(f);
  f.timing["phase"]=epoch==1?"cold_first":"resident";
  f.timing["mode"]=argv[2];f.timing["by_heads_and_detections_match"]=numeric;
  writeJson(f.path+".timing.json",f.timing);
  std::cout<<f.name<<" "<<f.timing.dump()<<std::endl;
  require(!lut||numeric,"LUT BY head/detection comparison failed");
 }
 std::cout<<(lut?"IMAGEMAKE_LUT_BY_PASS":"IMAGEMAKE_PLAIN_DIAGNOSTIC_COMPLETE")<<std::endl;
 return 0;
} catch(const std::exception& e){std::cerr<<"FAIL "<<e.what()<<std::endl;return 1;}
#endif
