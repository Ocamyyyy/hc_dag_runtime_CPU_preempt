#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Batchnorm算子 */
	class BatchnormNode : public OpNodeBase<BatchnormNode, OneResult>{
	public:
		Params variance;		///< Batchnorm的乘数因子
		Params mean;			///< Batchnorm加数因子

		ICRAFT_DECLARE_ATTRS(BatchnormNode) {
			ICRAFT_ATTR_FIELD(variance);
			ICRAFT_ATTR_FIELD(mean);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Batchnorm算子引用类 */
	class Batchnorm : public OpBase<Batchnorm, BatchnormNode> {
	public:
		/** 默认构造函数 */
		Batchnorm() = default;

		/**
		 * @brief 构造函数
		 * @param input		输入
		 * @param variance	乘数因子
		 * @param mean		加数因子
		 */
		XIR_DLL Batchnorm(Value input, Params variance, Params mean);
	};
}
