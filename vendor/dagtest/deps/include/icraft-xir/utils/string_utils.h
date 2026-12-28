#pragma once
#include <vector>
#include <string>

#include <icraft-xir/base/array.h>
#include <icraft-xir/base/dllexport.h>


namespace icraft::xir::utils {

	/**
	 * @brief 分割字符串
	 * @param seq	待分割的字符串
	 * @param delim	字符串的分割字符
	 * @return		字符串列表
	 */
	XIR_DLL std::vector<std::string> split(const std::string& seq, const std::string& delim);

	/**
	 * @brief RLE压缩字符串
	 * @param input		待压缩的字符串列表
	 * @return			压缩字符串
	 */
	XIR_DLL std::string rleCompress(const std::vector<std::string>& input);


	XIR_DLL std::string DecoTypeKey(std::string_view type_key);


	XIR_DLL std::string UnDecoTypeKey(const std::string& type_name);

	/**
	 * @brief 根据形状生成对应的 "***C" 字符串
	 * @param shape		形状
	 * @return			"***C" 字符串
	 */
	XIR_DLL std::string getC(const std::vector<int>& shape);

	/**
	 * @brief 根据形状生成对应的 "***C" 字符串
	 * @param shape		形状
	 * @return			"***C" 字符串
	 */
	XIR_DLL std::string getC(const icraft::xir::Array<int64_t>& shape);
}
