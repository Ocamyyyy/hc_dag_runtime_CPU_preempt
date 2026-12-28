#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Yolo算子 */
	class YoloNode : public OpNodeBase<YoloNode, OneResult> {
	public:
		Array<double> anchors;			///< anchors的初始值
		int64_t class_num;				///< 分类数量
		int64_t num;					///< anchors的数目
		Array<int64_t> mask;			///<
		int64_t max;					///< 每张图片含有的真实矩形框参数的个数
		double scale_x_y;				///<
		double confidence_thresh;		///< 置信度阈值
		double iou_thresh;				///< IOU阈值
		double beta_nms;				///<
		std::string nms_kind;			///< DEFAULT_NMS, GREEDY_NMS, DIOU_NMS, CORNERS_NMS四种

		ICRAFT_DECLARE_ATTRS(YoloNode) {
			ICRAFT_ATTR_FIELD(anchors);
			ICRAFT_ATTR_FIELD(class_num).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(num).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(mask);
			ICRAFT_ATTR_FIELD(max).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(scale_x_y);
			ICRAFT_ATTR_FIELD(confidence_thresh).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(iou_thresh).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(beta_nms);
			ICRAFT_ATTR_FIELD(nms_kind);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Yolo算子引用类 */
	class Yolo : public OpBase<Yolo, YoloNode> {
	public:
		/** 默认构造函数 */
		Yolo() = default;

		/**
		 * @brief 构造函数
		 * @param input					输入
		 * @param anchors				anchors的初始值
		 * @param class_num				分类数量
		 * @param num					anchors的数目
		 * @param mask
		 * @param max					每张图片含有的真实矩形框参数的个数
		 * @param scale_x_y
		 * @param confidence_thresh		置信度阈值
		 * @param iou_thresh			IOU阈值
		 * @param beta_nms
		 * @param nms_kind				DEFAULT_NMS, GREEDY_NMS, DIOU_NMS, CORNERS_NMS四种
		 */
		XIR_DLL Yolo(Value input, Array<double> anchors, int64_t class_num, int64_t num, Array<int64_t> mask,
			int64_t max, double scale_x_y, double confidence_thresh, double iou_thresh, double beta_nms, std::string nms_kind);
	};
}
