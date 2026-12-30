#include "applications/eo.h"
#include "icraft-xir/utils/json.hpp"
#include <filesystem>
#include <fstream>
#include <fcntl.h>
#include <unistd.h>
#include <iostream>
#include <stdexcept>
extern "C" int sha256_fd(int,char[65]);
int main(){
    char pattern[]="/tmp/hc-eo-reference-XXXXXX";const auto directory=mkdtemp(pattern);
    try{
        if(!directory)throw std::runtime_error("fixture directory");const auto root=std::filesystem::path(directory);
        std::ofstream(root/"input.bin",std::ios::binary)<<"abcd";
        const int descriptor=open((root/"input.bin").c_str(),O_RDONLY);char hash[65]{};
        if(descriptor<0||sha256_fd(descriptor,hash))throw std::runtime_error("fixture SHA");close(descriptor);
        nlohmann::json manifest={{"schema","eo-reference-replay-v1"},{"batch",{0,1}},
            {"assets",{{"unit",{{"path","input.bin"},{"bytes",4},{"sha256",hash}}}}}};
        const auto save=[&]{std::ofstream(root/"manifest.json")<<manifest.dump();};save();
        if(EoReferenceData::load(root.string(),(root/"manifest.json").string())->manifest_sha256.size()!=64)throw std::runtime_error("manifest identity");
        for(unsigned failure=0;failure<3;++failure){
            auto invalid=manifest;
            if(failure==0)invalid["assets"]["unit"]["sha256"]=std::string(64,'0');
            if(failure==1)invalid["assets"]["unit"]["bytes"]=5;
            if(failure==2)invalid["assets"]["unit"]["path"]="/etc/hosts";
            std::ofstream(root/"manifest.json")<<invalid.dump();bool rejected=false;
            try{EoReferenceData::load(root.string(),(root/"manifest.json").string());}catch(const std::exception&){rejected=true;}
            if(!rejected)throw std::runtime_error("invalid reference accepted");
        }
        std::filesystem::remove_all(root);std::cout<<"EO_REFERENCE_PASS identity/extent/path checks only; no board execution\n";return 0;
    }catch(const std::exception& error){if(directory)std::filesystem::remove_all(directory);std::cerr<<error.what()<<'\n';return 1;}
}
