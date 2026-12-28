#pragma once
#ifndef HOSTBKND_BACKEND_PCH_GUARD
#define HOSTBKND_BACKEND_PCH_GUARD
#include <icraft-xrt/core/backend.h>
#include <icraft-xrt/core/device.h>
#include "icraft-backends/hostbackend/dllexport.h"

namespace icraft {
	namespace xrt {
		/**
		 * @brief 表示Host类型后端, 后端表示一种计算资源，包含了所有其所支持的算子在该计算资源的前向实现
		 */
		class HostBackendNode : public NodeBase<HostBackendNode, BackendNode> {
		public:

			HOSTBKND_DLL HostBackendNode();

			HOSTBKND_DLL virtual void init(const NetworkView& networkview, const Device& device) override;

			HOSTBKND_DLL virtual void deinit() override;

			HOSTBKND_DLL virtual void apply() override {};

			HOSTBKND_DLL virtual void view(uint64_t start_index, uint64_t end_index) override {};

			HOSTBKND_DLL virtual Backend fork() override;

			HOSTBKND_DLL virtual MergedOps autoMerge() override;

			HOSTBKND_DLL virtual std::tuple < SerializeOp,
				std::vector< SerializeFtmp>> serialize(FlatbufferBuilder& builder, int64_t op_id) override;

			~HostBackendNode();

			friend class HostBackend;

		private:
			struct HostBkndParams;
			std::unique_ptr<HostBkndParams> params_;
			class HostBkndUtilFuncs;
			std::unique_ptr<HostBkndUtilFuncs> ufs_;
		};

		/** @brief Host类型后端引用类 */
		class HostBackend : public HandleBase<HostBackend, Backend, HostBackendNode> {
		public:
			/**
			 * @brief   设置HostBackend是否以fakeQf模式运行，fakeQf模式下定点前向不做截位和饱和，
			 *			主要用来对比adapted和generated算子前向结果
			 * @param	fakeQf	是否开启fakeQf模式
			 */
			HOSTBKND_DLL void setFakeQf(bool fakeQf);

			/**
			 * @brief   查询是否已开启fakeQf模式
			 * @return	是否已开启fakeQf模式
			 */
			HOSTBKND_DLL bool getFakeQf() const;

			/**
			 * @brief   设置CPU前向推理时算子库自动启用的线程数, 在某些情况下占用过多资源会导致问题，需要手动降低线程数
			 *			该变量是全局变量, 即不同的HostBackend对象共享该设置
			 * @param	num_threads  期望用于CPU推理加速的线程数
			 */
			HOSTBKND_DLL static void setThreadsNum(int num_threads);

			/**
			 * @brief   查询CPU前向推理时算子库自动启用的线程数, 该变量是全局变量, 即不同的HostBackend对象共享该设置
			 * @return	线程数
			 */
			HOSTBKND_DLL static int getThreadsNum();

			/**
			 * @brief   仅在BY指令仿真时有效，如果存在的话以指定的格式dump合并算子之后HardOp的中间Ftmps中指定id的Ftmps
			 * @param	ids	 希望dump的ftmp
			 * @param	path dump文件夹路径
			 * @param	format	dump的format
			 */
			HOSTBKND_DLL void dumpHiddenFtmp(const std::vector<int64_t>& ids, const std::string& path, const std::string& format = "");


			/**
			 * @brief   (开发接口)获取HostBackendUtilFuncs
			 * @return	HostBackendUtilFuncs
			 */
			HOSTBKND_DLL HostBackendNode::HostBkndUtilFuncs* getUFs() const;
		};
	}
}

#endif //HOSTBKND_BACKEND_PCH_GUARD