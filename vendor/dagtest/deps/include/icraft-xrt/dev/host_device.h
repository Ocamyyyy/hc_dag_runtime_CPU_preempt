#pragma once
#include <icraft-xrt/core/device.h>

namespace icraft::xrt {
	/** @brief 表示Host上内存区域的类型 */
	class HostMemRegionNode : public NodeBase<HostMemRegionNode, MemRegionNode> {
	private:
		virtual void init() override {};

		virtual void deinit() override {};

		XRT_DLL virtual void read(char* dest, const MemPtr& src, uint64_t byte_size) const override;

		XRT_DLL virtual void write(const MemPtr& dest, char* src, uint64_t byte_size) const override;

		XRT_DLL virtual MemChunk malloc(uint64_t byte_size, bool auto_free) const override;

		XRT_DLL virtual MemChunk malloc(MemPtr begin, uint64_t byte_size, FChunkDeleter deleter, bool auto_free) const override;

		XRT_DLL virtual void free(const MemPtr& src) const override;

		XRT_DLL virtual void memcpy(const MemPtr& dest, const MemPtr& src, uint64_t byte_size) const override;
	};

	/**
	 * @breif Host内存区域的引用类型.
	 */
	class HostMemRegion : public HandleBase<HostMemRegion, MemRegion, HostMemRegionNode> {};

	/**
	 * @brief 表示Host设备的类型.
	 */
	class HostDeviceNode : public NodeBase<HostDeviceNode, DeviceNode> {
	public:
		ICRAFT_DECLARE_DEVICE_NODE(HostDeviceNode) {
			ICRAFT_DEFAULT_MEM_REGION_FIELD(host, HostMemRegion);
		}

		/** 实现init接口 */
		virtual void init() override {};

		/** 实现deinit接口 */
		virtual void deinit() override {};

		/** 实现reset接口 */
		virtual void reset(int level) override {};

		/** 实现check接口 */
		virtual bool check(int level) const override { return true; };

		/** 实现showStatus接口 */
		virtual void showStatus(int level) const override {};

		/** 实现version接口 */
		virtual std::unordered_map<std::string, std::string> version() const override { 
			return {};
		};
	};

	class HostDevice : public HandleBase<HostDevice, Device, HostDeviceNode> {
	public:
		/**
		 * @brief 获取全局默认的HostDevice对象.
		 */
		XRT_DLL static HostDevice& Default();

		/**
		 * @brief 获取全局默认的HostDevice的内存区域对象.
		 */
		XRT_DLL static HostMemRegion& MemRegion();
	};
}
