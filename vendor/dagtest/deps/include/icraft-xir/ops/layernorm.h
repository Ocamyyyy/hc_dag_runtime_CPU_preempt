#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Layernorm算子 */
	class LayernormNode : public OpNodeBase<LayernormNode, OneResult> {
	public:
		Array<int64_t> axis;		///< 待归一化的维度
		double eps;					///< 防止除以0的小浮点数，默认为1e-5
		Optional<Params> gamma;		///< 仿射计算中的weight
		Optional<Params> beta;		///< 仿射计算中的bias

		ICRAFT_DECLARE_ATTRS(LayernormNode) {
			ICRAFT_ATTR_FIELD(axis);
			ICRAFT_ATTR_FIELD(eps).set_default(1e-5);
			ICRAFT_ATTR_FIELD(gamma);
			ICRAFT_ATTR_FIELD(beta);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Layernorm算子引用类 */
	class Layernorm : public OpBase<Layernorm, LayernormNode> {
	public:
		/** 默认构造函数 */
		Layernorm() = default;

		/**
		 * @brief 构造函数
		 * @param input 输入
		 * @param axis 待归一化的维度
		 * @param eps 防止除以0的小浮点数，默认为1e-5
		 * @param gamma 输入
		 * @param beta 输入
		 */
		XIR_DLL Layernorm(Value input, Array<int64_t> axis, double eps = 1e-5, Optional<Params> gamma = NullOpt,
			Optional<Params> beta = NullOpt);
	};
}
