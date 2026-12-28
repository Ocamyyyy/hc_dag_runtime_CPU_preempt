#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** 【已废弃】Region算子 */
	class RegionNode : public OpNodeBase<RegionNode, OutputLike> {
	public:
		int64_t class_num;				///< 类别数
		int64_t coords;					///< 定位一个物体需要的参数个数
		int64_t softmax;				///< 如果不为0则对类别做softmax
		int64_t num;					///< anchors的数目
		int64_t max;					///< 每张图片含有真是矩形框参数的个数
		double confidence_thresh;		///< 置信度阈值
		double iou_thresh;				///< IOU阈值
		Array<double> anchors;			///< anchors的初始值

		ICRAFT_DECLARE_ATTRS(RegionNode) {
			ICRAFT_ATTR_FIELD(class_num);
			ICRAFT_ATTR_FIELD(coords).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(softmax);
			ICRAFT_ATTR_FIELD(num).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(max).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(confidence_thresh).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(iou_thresh).set_lower_bound(0);
			ICRAFT_ATTR_FIELD(anchors);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** 【已废弃】Region算子引用类 */
	class Region : public OpBase<Region, RegionNode> {
	public:
		/** 默认构造函数 */
		Region() {
			// 标记：该类型已废弃
			ICRAFT_LOG(ERROR).append("Region has been deprecated and will be removed in a future version");
		};

		/**
		 * @brief 构造函数
		 * @param input				输入
		 * @param class_num			类别数
		 * @param coords			定位一个物体需要的参数个数
		 * @param softmax			如果不为0则对类别做softmax
		 * @param num				anchors的数目
		 * @param max				每张图片含有真是矩形框参数的个数
		 * @param confidence_thresh 置信度阈值
		 * @param iou_thresh		IOU阈值
		 * @param anchors			anchors的初始值
		 */
		XIR_DLL Region(Value input, int64_t class_num, int64_t coords, int64_t softmax, int64_t num, int64_t max,
			double confidence_thresh, double iou_thresh, Array<double> anchors);
	};
}
