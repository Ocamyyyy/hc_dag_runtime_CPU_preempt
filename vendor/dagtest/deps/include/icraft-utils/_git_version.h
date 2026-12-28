#pragma once

#include <string>

namespace icraft::utils {
	constexpr uint64_t MAJOR_VERSION_NUM = 3;
	constexpr uint64_t MINOR_VERSION_NUM = 3;
	constexpr uint64_t PATCH_VERSION_NUM = 0;
	constexpr uint64_t COMMITSINCETAG = 0;

	constexpr std::string_view COMMITID = "73e657e";
	constexpr std::string_view MODIFIED = "";
	constexpr std::string_view BUILDTIME = "2409111903";

	constexpr std::string_view MAIN_VERSION = "3.3.0.0";
	constexpr std::string_view FULL_VERSION = "3.3.0.0-73e657e(2409111903)";

    static constexpr std::string_view __version_string__ = "full_version: 3.3.0.0-73e657e(2409111903)";
}
    