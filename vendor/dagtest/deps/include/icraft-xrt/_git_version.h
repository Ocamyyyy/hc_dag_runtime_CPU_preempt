#pragma once

#include <string>

namespace icraft::xrt {
	constexpr uint64_t MAJOR_VERSION_NUM = 3;
	constexpr uint64_t MINOR_VERSION_NUM = 6;
	constexpr uint64_t PATCH_VERSION_NUM = 2;
	constexpr uint64_t COMMITSINCETAG = 0;

	constexpr std::string_view COMMITID = "06264b2";
	constexpr std::string_view MODIFIED = "";
	constexpr std::string_view BUILDTIME = "2409111903";

	constexpr std::string_view MAIN_VERSION = "3.6.2.0";
	constexpr std::string_view FULL_VERSION = "3.6.2.0-06264b2(2409111903)";

    static constexpr std::string_view __version_string__ = "full_version: 3.6.2.0-06264b2(2409111903)";
}
    