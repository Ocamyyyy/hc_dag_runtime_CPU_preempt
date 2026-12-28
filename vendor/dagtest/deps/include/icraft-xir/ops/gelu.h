#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Gelu算子 */
	class GeluNode : public OpNodeBase<GeluNode, OneResult, IsActivate> {
	public:
		XIR_DLL virtual void validate() const override;
	};


	/** Gelu算子引用类 */
	class Gelu : public OpBase<Gelu, GeluNode> {
	public:
		/** 默认构造函数 */
		Gelu() = default;

		/**
		 * @brief 构造函数
		 * @param input 输入
		 */
		XIR_DLL Gelu(Value input);
	};
}
