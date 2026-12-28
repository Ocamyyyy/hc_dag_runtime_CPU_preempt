#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Prelu算子 */
	class PreluNode : public OpNodeBase<PreluNode, OneResult, IsActivate> {
	public:
		Params alpha;		///< 负半轴的系数

		ICRAFT_DECLARE_ATTRS(PreluNode) {
			ICRAFT_ATTR_FIELD(alpha);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Prelu算子引用类 */
	class Prelu : public OpBase<Prelu, PreluNode> {
	public:
		/** 默认构造函数 */
		Prelu() = default;

		/**
		 * @brief 构造函数
		 * @param input 输入
		 * @param alpha 负半轴的系数
		 */
		XIR_DLL Prelu(Value input, Params alpha);
	};
}
