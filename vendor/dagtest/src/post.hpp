struct Box {
 int row;
 float score;
 double x,y,r,b;
 double area()const{return (r-x)*(b-y);}
};
double iou(const Box& a,const Box& b){
 double w=std::max(0.,std::min(a.r,b.r)-std::max(a.x,b.x));
 double h=std::max(0.,std::min(a.b,b.b)-std::max(a.y,b.y));
 double u=a.area()+b.area()-w*h;
 return u>0?w*h/u:0;
}
float sigmoid(float x){return 1.f/(1.f+std::exp(-x));}
vector<Box> decode(const Frame& f,const std::array<vector<float>,3>& logits){
 vector<Box> boxes;
 int row=0;
 for(int i=0;i<3;i++){
  int n=side[i];
  for(int a=0;a<3;a++)for(int j=0;j<n*n;j++,row++){
   auto prob=[&](int k){return sigmoid(logits[i][(6*a+k)*n*n+j]);};
   float score=prob(4)*prob(5);
   if(score<.44f)continue;
   float x=(2*prob(0)+(j%n-.5f))*(640/n),y=(2*prob(1)+(j/n-.5f))*(640/n);
   float w=2*prob(2),h=2*prob(3);
   double dx=w*w*anchors[i*6+a*2]*.5,dy=h*h*anchors[i*6+a*2+1]*.5;
   auto X=[&](double v){return std::clamp((v-f.geo.x)/f.geo.ratio,0.,double(f.image.cols));};
   auto Y=[&](double v){return std::clamp((v-f.geo.y)/f.geo.ratio,0.,double(f.image.rows));};
   boxes.push_back({row,score,X(x-dx),Y(y-dy),X(x+dx),Y(y+dy)});
  }
 }
 return boxes;
}
bool post(Frame& f){
 std::array<vector<float>,3> logits;
 auto start=w3_ns();
 for(int i=0;i<3;i++){
  int count=side[i]*side[i];logits[i].resize(count*18);
  for(int j=0;j<count;j++)for(int k=0;k<18;k++)
   logits[i][k*count+j]=f.heads[i][32*j+k]*scales[i];
 }
 f.timing["dequant_ms"]=ms(start);
 start=w3_ns();
 auto boxes=decode(f,logits);
 f.timing["decode_ms"]=ms(start);
 start=w3_ns();
 std::stable_sort(boxes.begin(),boxes.end(),[](const Box&a,const Box&b){return a.score>b.score;});
 vector<Box> keep;
 for(auto& b:boxes)
  if(std::none_of(keep.begin(),keep.end(),[&](const Box& k){return iou(k,b)>=.45;}))keep.push_back(b);
 f.timing["nms_ms"]=ms(start);
 save(f.path+".input.c4",f.input.data(),bytes);
 json result;
 bool pass=true;
 for(int i=0;i<3;i++){
  string suffix="."+std::to_string(i);
  auto& a=logits[i];vector<float> ref(a.size());
  save(f.path+suffix+".c32",f.heads[i].data(),f.heads[i].size());
  save(f.path+suffix+".f32",a.data(),a.size()*4);
  std::ifstream file(f.name+suffix+".f32",std::ios::binary);
  require(bool(file.read((char*)ref.data(),ref.size()*4))&&file.peek()==EOF,"BY length");
  double diff=0,sq=0,mx=0,aa=0,bb=0,ab=0;unsigned mismatches=0;
  for(size_t j=0;j<a.size();j++){
   double x=a[j],y=ref[j],d=std::abs(x-y);
   require(std::isfinite(y),"invalid golden");
   mx=std::max(mx,d);diff+=d;sq+=d*d;aa+=x*x;bb+=y*y;ab+=x*y;
   mismatches+=std::lround(x/scales[i])!=std::lround(y/scales[i]);
  }
  result["heads"].push_back({{"side",side[i]},{"scale",scales[i]},{"elements",a.size()},
   {"int8_mismatches",mismatches},{"max_abs",mx},{"mae",diff/a.size()},
   {"rmse",std::sqrt(sq/a.size())},{"cosine",aa*bb>0?ab/std::sqrt(aa*bb):0}});
  pass=pass&&mismatches==0&&mx<=1e-5;
 }
 json ref;std::ifstream(f.name+".json")>>ref;
 result["candidate_count"]=boxes.size();result["count"]=keep.size();
 result["detections"]=json::array();
 bool matched=ref.at("count")==keep.size()&&ref.at("candidate_count")==boxes.size();
 for(auto& b:keep){
  std::array<double,4> xy={b.x,b.y,b.r,b.b};
  result["detections"].push_back({{"row_index",b.row},{"score",b.score},{"xyxy",xy}});
  bool hit=false;
  for(auto& g:ref.at("detections"))if(g.at("row_index")==b.row){
   hit=std::abs(g.at("score").get<double>()-b.score)<=1e-5;
   for(int k=0;k<4;k++)hit=hit&&std::abs(g.at("xyxy")[k].get<double>()-xy[k])<=.01;
  }
  matched=matched&&hit;
  cv::rectangle(f.image,{cvRound(b.x),cvRound(b.y)},{cvRound(b.r),cvRound(b.b)},{0,255,255},2);
  cv::putText(f.image,cv::format("ship %.2f",b.score),{cvRound(b.x),std::max(15,cvRound(b.y)-3)},cv::FONT_HERSHEY_SIMPLEX,.46,{0,255,255},1,cv::LINE_AA);
 }
 result["detections_match"]=matched;result["pass"]=matched&&pass;
 writeJson(f.path+".json",result);
 require(cv::imwrite(f.path+".png",f.image),"annotated PNG");
 return matched&&pass;
}
