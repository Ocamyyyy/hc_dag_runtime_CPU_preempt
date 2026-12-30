#include "model/scheduling_contract.h"
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

int main(){
    char path[]="/tmp/hc-demands-XXXXXX";int descriptor=mkstemp(path);
    if(descriptor<0)return 1;close(descriptor);
    try{
        chapter4::Contract contract;contract.tick_ns=1000;contract.cpus={0,1};
        chapter4::Task task;task.id=0;task.hard=true;task.period=1000;task.deadline=100;task.priority=0;
        chapter4::Node node;node.id=0;node.external_id="stage";node.type=NodeType::CPU;node.resource=0;node.execution=10;
        task.nodes[0]=node;contract.tasks[0]=task;
        std::ofstream(path)<<R"({"unit":"ns","parameter_classes":[{"application":"application","node_aliases":["stage"],"resource":"CPU0","proposed_scheduling_demand_ns":9501}],"DPR":[]})";
        chapter4::validate_reserved_demands(contract,path,{{0,"application"}});
        contract.tasks[0].nodes[0].execution=11;
        bool rejected=false;try{chapter4::validate_reserved_demands(contract,path,{{0,"application"}});}catch(const std::exception&){rejected=true;}
        if(!rejected)throw std::runtime_error("mixed reservation and analysis accepted");
        unlink(path);std::cout<<"RESERVATION_PASS ns ceiling exactly once; frozen demand mismatch rejected\n";return 0;
    }catch(const std::exception& error){unlink(path);std::cerr<<error.what()<<'\n';return 1;}
}
