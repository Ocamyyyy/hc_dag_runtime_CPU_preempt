#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** 【已废弃】MultiYolo算子 */
	class MultiYoloNode : public OpNodeBase<MultiYoloNode, OutputLike> {
	public:
		int64_t class_num;		///<类别数量
		double thresh_value;	///<阈值
		double nms_thresh;		///<NMS阈值
		double hier_thresh;

		ICRAFT_DECLARE_ATTRS(MultiYoloNode) {
			ICRAFT_ATTR_FIELD(class_num);
			ICRAFT_ATTR_FIELD(thresh_value);
			ICRAFT_ATTR_FIELD(nms_thresh);
			ICRAFT_ATTR_FIELD(hier_thresh);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** 【已废弃】MultiYolo算子引用类 */
	class MultiYolo : public OpBase<MultiYolo, MultiYoloNode> {
	public:
		/** 默认构造函数 */
		MultiYolo() {
			// 标记：该类型已废弃
			ICRAFT_LOG(ERROR).append("MultiYolo has been deprecated and will be removed in a future version");
		};

		/**
		 * @brief 构造函数
		 * @param inputs		输入
		 * @param class_num		类别数量
		 * @param thresh_value	阈值
		 * @param nms_thresh	NMS阈值
		 * @param hier_thresh
		 */
		XIR_DLL MultiYolo(Array<Value> inputs, int64_t class_num, double thresh_value, double nms_thresh,
			double hier_thresh);
	};
}
