#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** 【已废弃】先验框 */
	class PriorBoxNode : public NodeBase<PriorBoxNode, Node> {
	public:
		int64_t class_num;
		double min_size;
		double max_size;
		Array<double> aspect_ratio;
		bool flip;
		bool clip;
		Array<double> variance;
		double step;
		int64_t bottom_num;
		double valid_thresh;
		double nms_thresh;
		int64_t valid_num;

		virtual void accept(AttrVisitor& visitor) override {
			visitor.visit("class_num", class_num);
			visitor.visit("min_size", min_size);
			visitor.visit("max_size", max_size);
			visitor.visit_array("aspect_ratio", aspect_ratio);
			visitor.visit("flip", flip);
			visitor.visit("clip", clip);
			visitor.visit_array("variance", variance);
			visitor.visit("step", step);
			visitor.visit("bottom_num", bottom_num);
			visitor.visit("valid_thresh", valid_thresh);
			visitor.visit("nms_thresh", nms_thresh);
			visitor.visit("valid_num", valid_num);
		};
	};


	/** 【已废弃】先验框引用类 */
	class PriorBox : public HandleBase<PriorBox, Handle, PriorBoxNode> {
	public:
		/** 默认构造函数 */
		PriorBox() {
			// 标记：该类型已废弃
			ICRAFT_LOG(ERROR).append("PriorBox has been deprecated and will be removed in a future version");
		};

		/** 构造函数 */
		XIR_DLL PriorBox(int64_t class_num, double min_size, double max_size, Array<double> aspect_ratio,
			bool flip, bool clip, Array<double> variance, double step, int64_t bottom_num, double valid_thresh,
			double nms_thresh, int64_t valid_num);
	};


	/** 【已废弃】SSDOutput算子 */
	class SSDOutputNode : public OpNodeBase<SSDOutputNode, OutputLike> {
	public:
		Array<PriorBox> prior_boxes;	//< 先验框

		ICRAFT_DECLARE_ATTRS(SSDOutputNode) {
			ICRAFT_ATTR_FIELD(prior_boxes);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** 【已废弃】SSDOutput算子引用类 */
	class SSDOutput : public OpBase<SSDOutput, SSDOutputNode> {
	public:
		/** 默认构造函数 */
		SSDOutput() {
			// 标记：该类型已废弃
			ICRAFT_LOG(ERROR).append("SSDOutput has been deprecated and will be removed in a future version");
		};

		/**
		 * @brief 构造函数
		 * @param inputs			输入
		 * @param prior_boxes		先验框
		 */
		XIR_DLL SSDOutput(Array<Value> inputs, Array<PriorBox> prior_boxes);
	};
}
