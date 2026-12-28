#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Elu算子 */
	class EluNode : public OpNodeBase<EluNode, OneResult, IsActivate> {
	public:
		double alpha;		///< 负半轴的系数

		ICRAFT_DECLARE_ATTRS(EluNode) {
			ICRAFT_ATTR_FIELD(alpha).set_default(1.0);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Elu算子引用类 */
	class Elu : public OpBase<Elu, EluNode> {
	public:
		/** 默认构造函数 */
		Elu() = default;

		/**
		 * @brief 构造函数
		 * @param input 输入
		 * @param alpha 负半轴的系数
		 */
		XIR_DLL Elu(Value input, double alpha = 1.0);
	};
}
