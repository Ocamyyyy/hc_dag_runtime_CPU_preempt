#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Silu算子 */
	class SiluNode : public OpNodeBase<SiluNode, OneResult, IsActivate> {
	public:
		XIR_DLL virtual void validate() const override;
	};


	/** Silu算子引用类 */
	class Silu : public OpBase<Silu, SiluNode> {
	public:
		/** 默认构造函数 */
		Silu() = default;

		/**
		 * @brief 构造函数
		 * @param input 输入
		 */
		XIR_DLL Silu(Value input);
	};
}
