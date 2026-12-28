#pragma once
#include <icraft-xir/core/operation.h>


namespace icraft::xir {

	/** Route算子 */
	class RouteNode : public OpNodeBase<RouteNode, OneResult> {
	public:
		int64_t groups;			///< 分组数量, 默认为1
		int64_t group_id;		///< 拼接序号, 默认为0

		ICRAFT_DECLARE_ATTRS(RouteNode) {
			ICRAFT_ATTR_FIELD(groups).set_default(1).set_lower_bound(1);
			ICRAFT_ATTR_FIELD(group_id).set_default(0).set_lower_bound(0);
		}

		XIR_DLL virtual void validate() const override;
	};


	/** Route算子引用类 */
	class Route : public OpBase<Route, RouteNode> {
	public:
		/** 默认构造函数 */
		Route() = default;

		/**
		 * @brief 构造函数
		 * @param inputs	输入
		 * @param groups	分组数量, 默认为1
		 * @param group_id	拼接序号, 默认为0
		 */
		XIR_DLL Route(Array<Value> inputs, int64_t groups = 1, int64_t group_id = 0);
	};
}
