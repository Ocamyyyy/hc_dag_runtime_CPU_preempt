#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** ClampScalar算子 */
	class ClampScalarNode : public OpNodeBase<ClampScalarNode, OneResult, IsActivate> {
	public:
		double min;					///< 裁剪的最小值，默认负无穷
		double max;					///< 裁剪的最大值，默认正无穷

		ICRAFT_DECLARE_ATTRS(ClampScalarNode) {
			ICRAFT_ATTR_FIELD(min).set_default(-std::numeric_limits<double>::infinity());
			ICRAFT_ATTR_FIELD(max).set_default(std::numeric_limits<double>::infinity());
		}

		XIR_DLL virtual void validate() const override;
	};


	/** ClampScalar算子引用类 */
	class ClampScalar : public OpBase<ClampScalar, ClampScalarNode> {
	public:
		/** 默认构造函数 */
		ClampScalar() = default;

		/**
		 * @brief 构造函数
		 * @param input		输入
		 * @param min		裁剪的最小值，默认负无穷
		 * @param max		裁剪的最大值，默认正无穷
		 */
		XIR_DLL ClampScalar(Value input, double min = -std::numeric_limits<double>::infinity(), double max = std::numeric_limits<double>::infinity());
	};
}
