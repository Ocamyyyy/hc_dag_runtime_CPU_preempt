#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Relu算子 */
	class ReluNode : public OpNodeBase<ReluNode, OneResult, IsActivate> {
	public:
		double alpha;			///< 负半轴的系数
		double max_value;		///< Relu的最大值
		double threshold;		///< Relu的转折点

		ICRAFT_DECLARE_ATTRS(ReluNode) {
			ICRAFT_ATTR_FIELD(alpha).set_default(0);
			ICRAFT_ATTR_FIELD(max_value).set_default(std::numeric_limits<double>::infinity());
			ICRAFT_ATTR_FIELD(threshold).set_default(0);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Relu算子引用类 */
	class Relu : public OpBase<Relu, ReluNode> {
	public:
		/** 默认构造函数 */
		Relu() = default;

		/**
		 * @brief 构造函数
		 * @param input		输入
		 * @param alpha		负半轴的系数
		 * @param max_value Relu的最大值
		 * @param threshold Relu的转折点
		 */
		XIR_DLL Relu(Value input, double alpha = 0, double max_value = std::numeric_limits<double>::infinity(),
			double threshold = 0);
	};
}
