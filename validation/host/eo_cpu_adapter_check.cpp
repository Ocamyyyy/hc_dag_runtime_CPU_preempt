#include "api.h"
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <unistd.h>

namespace {
void check(bool success, const char* message) { if (!success) throw std::runtime_error(message); }
}
int main(int argc, char** argv) {
    DagRuntime* session = nullptr;
    std::string directory;
    try {
        check(argc == 2,"EO asset directory required");
        std::filesystem::current_path(argv[1]);
        char temporary[] = "/tmp/hc-eo-cpu-XXXXXX";
        check(mkdtemp(temporary) != nullptr,"CPU temporary directory");
        directory = temporary;
        const auto output = directory + "/node-output";
        const DagConfig config{output.c_str(),0,0};
        char error[512]{};
        session = dag_create(&config,error,sizeof(error));
        if (!session) throw std::runtime_error(error);
        check(!dag_job_begin(session,1,0,0),"CPU-only job");
        const unsigned char* rgb = nullptr;
        std::size_t bytes = 0;
        check(!dag_prepare(session,0,&rgb,&bytes) && bytes == 1228800,"real CPU letterbox/RGB");
        DagTicket tickets[2]{};
        for (unsigned half = 0; half < 2; ++half)
            check(!dag_image_submit(session,half,DAG_CPU,1,rgb+half*614400,614400,&tickets[half]),"independent CPU ImageMake submission");
        check(!dag_execute(session,tickets[1]) && !dag_execute(session,tickets[0]),"real CPU ImageMake reverse sibling order");
        const unsigned char* joined = nullptr;
        check(!dag_join(session,tickets[0],tickets[1],&joined,&bytes) && bytes == 1638400,"real CPU stitch");
        for (std::size_t offset = 3; offset < bytes; offset += 4)
            check(joined[offset] == 0,"actual C4 padding lane");
        const DagDetection boxes[2]{{0,.9f,10,10,30,30},{1,.8f,10,10,30,30}};
        DagTicket nms = 0;
        check(!dag_nms_submit(session,DAG_CPU,boxes,2,&nms) && !dag_execute(session,nms),"real CPU NMS");
        const void* kept = nullptr;
        check(!dag_output(session,nms,&kept,&bytes) && bytes == sizeof(DagDetection),"NMS kept one overlapping box");
        const DagDetection* decoded = nullptr;
        std::size_t count = 0;
        check(dag_decode(session,&decoded,&count) != 0,"Decode refuses nonexistent NPU heads; no replay");
        dag_destroy(session); session = nullptr;
        std::filesystem::remove_all(directory);
        std::cout << "EO real CPU node API: PASS; Prepare/ImageMake_1/ImageMake_0/Stitch/NMS; NPU and MMIO NOT EXECUTED\n";
        return 0;
    } catch (const std::exception& error) {
        if (session) dag_destroy(session);
        if (!directory.empty()) std::filesystem::remove_all(directory);
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
