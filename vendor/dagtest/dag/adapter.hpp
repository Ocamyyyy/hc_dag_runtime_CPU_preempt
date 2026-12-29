#pragma once
extern "C" void hc_cpu_checkpoint(void) __attribute__((weak));
extern "C" {
#include "nms.h"
}
namespace dag {
inline void cpu_keep_into(const vector<Box>& sorted,vector<Box>& result) {
 result.clear();result.reserve(sorted.size());
 for(const auto& b:sorted){
  if(hc_cpu_checkpoint)hc_cpu_checkpoint();
  if(std::none_of(result.begin(),result.end(),[&](const Box& k){return iou(k,b)>=.45;}))result.push_back(b);
 }
}
inline vector<Box> cpu_keep(const vector<Box>& sorted) {vector<Box> result;cpu_keep_into(sorted,result);return result;}
inline void integer_boxes_into(const vector<Box>& sorted,vector<DagNmsBox>& result) {
 result.clear();result.reserve(sorted.size());
 require(sorted.size()<=DAG_NMS_MAX,"NMS candidate count exceeds 8192; no truncation");
 for(const auto& b:sorted){
  require(std::isfinite(b.x)&&std::isfinite(b.y)&&std::isfinite(b.r)&&std::isfinite(b.b)
          &&b.x>=0&&b.y>=0&&b.r>=b.x&&b.b>=b.y&&b.r<=65535&&b.b<=65535,"NMS coordinate range");
  DagNmsBox q{(uint16_t)std::floor(b.x),(uint16_t)std::floor(b.y),
              (uint16_t)std::ceil(b.r),(uint16_t)std::ceil(b.b),0};
  require(uint64_t(q.x1-q.x0)*(q.y1-q.y0)<=0x7fffff,"NMS area exceeds 23 bits");
  result.push_back(q);
 }
}
inline vector<DagNmsBox> integer_boxes(const vector<Box>& sorted){vector<DagNmsBox> result;integer_boxes_into(sorted,result);return result;}
inline vector<Box> mask_boxes(const vector<Box>& sorted,const uint32_t *mask){
 vector<Box> result;
 for(size_t i=0;i<sorted.size();i++)if(mask[i/32]&(1u<<(i%32)))result.push_back(sorted[i]);
 return result;
}
inline bool same_boxes(const vector<Box>& a,const vector<Box>& b){
 if(a.size()!=b.size())return false;
 for(size_t i=0;i<a.size();i++)if(a[i].row!=b[i].row||a[i].score!=b[i].score
    ||a[i].x!=b[i].x||a[i].y!=b[i].y||a[i].r!=b[i].r||a[i].b!=b[i].b)return false;
 return true;
}
inline json box_json(const vector<Box>& b){
 json result=json::array();
 for(const auto& v:b)result.push_back({{"row_index",v.row},{"score",v.score},{"xyxy",{v.x,v.y,v.r,v.b}}});
 return result;
}
}
