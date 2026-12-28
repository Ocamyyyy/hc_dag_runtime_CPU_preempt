#pragma once
#include <icraft-xir/base/dllexport.h>
#include <filesystem>
#include <optional>


namespace icraft::xir::utils {

	/**
	 * @brief 加载指定路径的DLL
	 * @param dll_file	DLL的文件路径
	 * @return	DLL的句柄
	 */
	XIR_DLL void* LoadDLLByPath(const std::filesystem::path& dll_file);

	/**
	 * @brief 加载XIR的动态链接库同一路径下指定目标名称的DLL
	 * @param target_name	目标名称，即CMake中的target名称
	 */
	XIR_DLL void* LoadDLLInBinDir(const std::string& target_name);

	/**
	 * @brief 在环境变量所指定的路径中搜索目标对应的DLL
	 * @param target_name	目标名称，即CMake中的target名称
	 * @param env_var		环境变量的名称
	 */
	XIR_DLL std::optional<std::string> SearchDLLByEnvVar(const std::string& target_name, const std::string& env_var);

	/**
	 * @brief 根据type_key加载对应的DLL
	 * @param type_key	目标类型对应的type_key
	 */
	XIR_DLL int SearchAndLoadDlls(const std::string& type_key);


	/// @cond
	namespace detail {
		XIR_DLL std::string GetDLLDir();

		XIR_DLL std::string GetDLLFileName(const std::string& target_name);
	}
	/// @cond
}
