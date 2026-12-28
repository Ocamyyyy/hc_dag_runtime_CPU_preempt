#pragma once

#include <string>

namespace icraft::xir {
	constexpr uint64_t MAJOR_VERSION_NUM = 3;
	constexpr uint64_t MINOR_VERSION_NUM = 6;
	constexpr uint64_t PATCH_VERSION_NUM = 2;
	constexpr uint64_t COMMITSINCETAG = 0;

	constexpr std::string_view COMMITID = "ac71183";
	constexpr std::string_view MODIFIED = "";
	constexpr std::string_view BUILDTIME = "2409111903";

	constexpr std::string_view MAIN_VERSION = "3.6.2.0";
	constexpr std::string_view FULL_VERSION = "3.6.2.0-ac71183(2409111903)";

    static constexpr std::string_view __version_string__ = "full_version: 3.6.2.0-ac71183(2409111903)";
}
    