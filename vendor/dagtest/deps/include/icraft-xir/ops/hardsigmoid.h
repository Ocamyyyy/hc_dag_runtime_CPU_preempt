#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Hardsigmoid算子 */
	class HardsigmoidNode : public OpNodeBase<HardsigmoidNode, OneResult, IsActivate> {
	public:
		double alpha;		///< Hardsigmoid的系数α，默认为1/6
		double beta;		///< Hardsigmoid的系数β，默认为0.5

		ICRAFT_DECLARE_ATTRS(HardsigmoidNode) {
			ICRAFT_ATTR_FIELD(alpha).set_default(1.0 / 6.0);
			ICRAFT_ATTR_FIELD(beta).set_default(0.5);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Hardsigmoid算子引用类 */
	class Hardsigmoid : public OpBase<Hardsigmoid, HardsigmoidNode> {
	public:
		/** 默认构造函数 */
		Hardsigmoid() = default;

		/**
		 * @brief 构造函数
		 * @param input 输入
		 * @param alpha	Hardsigmoid的系数α，默认为1/6
		 * @param beta	Hardsigmoid的系数β，默认为0.5
		 */
		XIR_DLL Hardsigmoid(Value input, double alpha = 1.0 / 6.0, double beta = 0.5);
	};
}
