#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Reorg算子 */
	class ReorgNode : public OpNodeBase<ReorgNode, OneResult> {
	public:
		int64_t stride;		///< 滑动步长

		ICRAFT_DECLARE_ATTRS(ReorgNode) {
			ICRAFT_ATTR_FIELD(stride).set_default(1).set_lower_bound(1);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Reorg算子引用类 */
	class Reorg : public OpBase<Reorg, ReorgNode> {
	public:
		/** 默认构造函数 */
		Reorg() = default;

		/**
		 * @brief 构造函数
		 * @param input		输入
		 * @param stride	滑动步长
		 */
		XIR_DLL Reorg(Value input, int64_t stride);
	};
}
