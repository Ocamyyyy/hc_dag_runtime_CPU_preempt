#pragma once
#include <icraft-xir/core/node.h>


namespace icraft::xir {

	/** 表示算子的编译目标的类型 */
	class CompileTargetNode : public Node {
	public:
		virtual void accept(AttrVisitor& visitor) override {}
	};


	/** 编译目标的引用类型 */
	class CompileTarget : public VirtualBase<CompileTarget, Handle, CompileTargetNode> {};


	/** 表示Host编译目标的类型 */
	class HostTargetNode : public NodeBase<HostTargetNode, CompileTargetNode> {
	public:
		bool reduceAccept(CompileTargetNode* other, const ReduceVisitor& reduce) const { return true; }
	};


	/** Host编译目标的引用类型 */
	class HostTarget : public HandleBase<HostTarget, CompileTarget, HostTargetNode> {};


	/** 表示FPGA编译目标的类型 */
	class FPGATargetNode : public NodeBase<FPGATargetNode, CompileTargetNode> {
	public:
		bool reduceAccept(FPGATargetNode* other, const ReduceVisitor& reduce) const { return true; }
	};


	/** FPGA编译目标的引用类型 */
	class FPGATarget : public HandleBase<FPGATarget, CompileTarget, FPGATargetNode> {};


	/** 表示Custom编译目标的类型 */
	class CustomTargetNode : public NodeBase<CustomTargetNode, CompileTargetNode> {
	public:
		bool reduceAccept(CustomTargetNode* other, const ReduceVisitor& reduce) const { return true; }
	};


	/** Custom编译目标的引用类型 */
	class CustomTarget : public HandleBase<CustomTarget, CompileTarget, CustomTargetNode> {};


	/** 表示Buyi编译目标的类型 */
	class BuyiTargetNode : public NodeBase<BuyiTargetNode, CompileTargetNode> {
	public:
		bool reduceAccept(BuyiTargetNode* other, const ReduceVisitor& reduce) const { return true; }
	};


	/** Buyi编译目标的引用类型 */
	class BuyiTarget : public HandleBase<BuyiTarget, CompileTarget, BuyiTargetNode> {};


	/** 表示Zhuge编译目标的类型 */
	class ZhugeTargetNode : public NodeBase<ZhugeTargetNode, CompileTargetNode> {
	public:
		bool reduceAccept(ZhugeTargetNode* other, const ReduceVisitor& reduce) const { return true; }
	};

	/** Zhuge编译目标的引用类型 */
	class ZhugeTarget : public HandleBase<ZhugeTarget, CompileTarget, ZhugeTargetNode> {};
}
