#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** 平均池化算子 */
	class AvgpoolNode : public OpNodeBase<AvgpoolNode, OneResult> {
	public:
		int64_t pool_width;				///< 池化窗口宽度
		int64_t pool_height;			///< 池化窗口高度
		int64_t stride_width;			///< 池化滑动宽度，默认为1
		int64_t stride_height;			///< 池化滑动高度，默认为1
		int64_t pad_top;				///< 池化上方Pad，默认为0
		int64_t pad_bottom;				///< 池化下方Pad，默认为0
		int64_t pad_left;				///< 池化左方Pad，默认为0
		int64_t pad_right;				///< 池化右方Pad，默认为0
		int64_t divisor_override;		///< 覆盖池化的除数，默认为0表示不覆盖
		bool count_include_pad;			///< 平均时是否包含pad数据，默认不包含

		ICRAFT_DECLARE_ATTRS(AvgpoolNode) {
			ICRAFT_ATTR_FIELD(pool_width).set_lower_bound(1);
			ICRAFT_ATTR_FIELD(pool_height).set_lower_bound(1);
			ICRAFT_ATTR_FIELD(stride_width).set_default(1).set_lower_bound(1);
			ICRAFT_ATTR_FIELD(stride_height).set_default(1).set_lower_bound(1);
			ICRAFT_ATTR_FIELD(pad_top).set_default(0);
			ICRAFT_ATTR_FIELD(pad_bottom).set_default(0);
			ICRAFT_ATTR_FIELD(pad_left).set_default(0);
			ICRAFT_ATTR_FIELD(pad_right).set_default(0);
			ICRAFT_ATTR_FIELD(divisor_override).set_default(0);
			ICRAFT_ATTR_FIELD(count_include_pad).set_default(false);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** 平均池化算子引用类 */
	class Avgpool : public OpBase<Avgpool, AvgpoolNode> {
	public:
		/** 默认构造函数 */
		Avgpool() = default;

		/**
		 * @brief 构造函数
		 * @param input				池化的输入
		 * @param pool_width		池化窗口宽度
		 * @param pool_height		池化窗口高度
		 * @param stride_width		池化滑动宽度
		 * @param stride_height		池化滑动高度
		 * @param pad_top			池化上方Pad
		 * @param pad_bottom		池化下方Pad
		 * @param pad_left			池化左方Pad
		 * @param pad_right			池化右方Pad
		 * @param divisor_override	覆盖池化的除数，默认为0不覆盖
		 * @param count_include_pad	平均时是否包含pads数据，默认为false
		 */
		XIR_DLL Avgpool(Value input, int64_t pool_width, int64_t pool_height, int64_t stride_width,
			int64_t stride_height, int64_t pad_top, int64_t pad_bottom, int64_t pad_left, int64_t pad_right,
			bool count_include_pad = false, int64_t divisor_override = 0);

		/**
		 * @brief 构造函数
		 * @param input				池化的输入
		 * @param pool_size			池化窗口尺寸，高度和宽度相同
		 * @param stride			池化滑动长度，高度和宽度相同
		 * @param pad_top_bottom	池化上下方Pad
		 * @param pad_left_right	池化左右方Pad
		 * @param divisor_override	覆盖池化的除数，默认为0不覆盖
		 * @param count_include_pad	平均时是否包含pads数据，默认为false
		 */
		Avgpool(Value input, int64_t pool_size, int64_t stride, int64_t pad_top_bottom, int64_t pad_left_right,
			bool count_include_pad = false, int64_t divisor_override = 0)
			: Avgpool(input, pool_size, pool_size, stride, stride, pad_top_bottom, pad_top_bottom,
				pad_left_right, pad_left_right, count_include_pad, divisor_override) {}

		/**
		 * @brief 构造函数
		 * @param input				池化的输入
		 * @param pool_size			池化窗口尺寸，高度和宽度相同
		 * @param stride			池化滑动长度，高度和宽度相同
		 * @param pad				池化上下左右方Pad
		 * @param divisor_override	覆盖池化的除数，默认为0不覆盖
		 * @param count_include_pad	平均时是否包含pads数据，默认为false
		 */
		Avgpool(Value input, int64_t pool_size, int64_t stride, int64_t pad, bool count_include_pad = false, int64_t divisor_override = 0)
			: Avgpool(input, pool_size, stride, pad, pad, divisor_override, count_include_pad) {}
	};
}
