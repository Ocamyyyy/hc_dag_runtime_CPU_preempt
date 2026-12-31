"""Documentation and hardware applicability audit derived from immutable traces."""
from itertools import combinations
import json
from pathlib import Path
from experiments.real_heterogeneous.pilot_scenarios import read,save
from experiments.real_heterogeneous.eo_priority.runner import csv_rows


def document(package):
    rows=[];examples=[]
    for mode in ('BUDGET','MEASURED_REFERENCE'):
        trace=read(package/'simulation_reference'/mode/'runtime_trace.json')
        destination=package/'simulation_reference'/mode
        # These tables derive only from actual observed interval ownership.
        groups={}
        for interval in trace:
            label=interval['label']
            if label and label[0]=='cpu':groups.setdefault((interval['resource'],tuple(label)),[]).append(interval)
        preemptions=[]
        for (resource,label),pieces in groups.items():
            pieces.sort(key=lambda x:x['start'])
            for a,b in zip(pieces,pieces[1:]):
                if a['end']<b['start']:preemptions.append(dict(resource=resource,task_id=label[1],job_id=label[2],node_id=label[3],interrupted_ms=a['end'],resumed_ms=b['start'],observed_gap_ms=b['start']-a['end']))
        csv_rows(destination/'cpu_preemptions.csv',preemptions)
        configurations=[];residency=[]
        for resource in [10,11]:
            old='Bypass';resident_start=0
            config_intervals=[x for x in trace if x['resource']==resource and x['label'] and x['label'][0]=='config']
            for interval in sorted(config_intervals,key=lambda x:x['start']):
                target=interval['label'][4]
                residency.append(dict(resource=resource,bitstream=old,start_ms=resident_start,end_ms=interval['start'],phase='resident_until_DPR_start'))
                configurations.append(dict(resource=resource,start_ms=interval['start'],end_ms=interval['end'],old_bitstream=old,new_bitstream=target,function_changed=old!=target,task_id=interval['label'][1],job_id=interval['label'][2]))
                old=target;resident_start=interval['end']
            residency.append(dict(resource=resource,bitstream=old,start_ms=resident_start,end_ms=300001,phase='resident_until_window_end'))
        csv_rows(destination/'rp_configuration_sequence.csv',configurations);csv_rows(destination/'rp_resident_intervals.csv',residency)
        resources={r:sorted([x for x in trace if x['resource']==r and x['label'] is not None],key=lambda x:x['start']) for r in [10,11,20]}
        for a,b in combinations(resources,2):
            left=resources[a];right=resources[b];i=j=0;duration=0;count=0
            while i<len(left) and j<len(right):
                x,y=left[i],right[j];lo=max(x['start'],y['start']);hi=min(x['end'],y['end'])
                if lo<hi:
                    duration+=hi-lo;count+=1
                    if count<=5:examples.append(dict(mode=mode,resources=[a,b],start_ms=lo,end_ms=hi,labels=[x['label'],y['label']]))
                if x['end']<=y['end']:i+=1
                else:j+=1
            rows.append(dict(mode=mode,resource_a=a,resource_b=b,overlap_ms=duration,overlap_segments=count,strict_W3_serial_compatible=duration==0))
    csv_rows(package/'deployment_evidence/model_shared_domain_overlaps.csv',rows)
    save(package/'deployment_evidence/overlap_examples.json',examples)
    save(package/'resource_constraints.json',dict(MODEL_EXPERIMENT_READY=True,DEPLOYMENT_APPROVED=False,
        model=dict(CPU='preemptive fixed-priority',RP='per-RP nonpreemptive config+compute',NPU='single nonpreemptive; no Rec',Rec='one mutually exclusive configuration interface'),
        actual_W3=dict(status='REQUIRES_MAINLINE2_REVIEW',strict_global_serial_model_matches_trace=all(r['strict_W3_serial_compatible'] for r in rows),
            source='deployment_evidence/r22_resource_constraints.json',no_proof_of_arbitrary_RP_RP_NPU_or_compute_DPR_parallelism=True),
        requires=['confirm W3 protection granularity and frame-boundary leases','CPU physical affinity and service-time conditions','DMA/DDR/Buffer ownership and bounded waits','four SAR releases require cache/archive review beyond two jobs','actual event/overrun/reuse feedback integration'],
        no_NPU_session_DPR_ban=True,no_hardware_fallback=True,original_formal_results_unchanged=True))
    (package/'README.md').write_text('''# 第四章4.5.3板测候选：QHA/93608

本合同由用户明确选择，综合考虑能耗和Soft响应；不是30次搜索的最低能耗方案。最低能耗仍为LLH-only/93601，上界786.775556 mW，正式排名和原始结果保持不变。

本候选mapping_id为`4c31c2b7d7e6b532`，长期设计功率界为[788.455533,788.455533] mW，状态BOUND_ONLY；未确认状态循环，不称EXACT，不是板端实测功率。相对同资格TIME_FIRST上界810.836399 mW的节能约2.76%。

## 场景及参数

| 任务 | 节点/边 | 周期/ms | 截止期/ms | Offset/ms | 优先级 |
|---|---:|---:|---:|---:|---:|
| Hard EO | 8/8 | 60001 | 60000 | 0 | 0（较高） |
| Hard SAR | 31/36 | 75001 | 75000 | 0 | 1 |
| Soft EO1 | 6/5 | 15000 | Best effort | 7300 | 在线 |
| Soft EO2 | 6/5 | 60000 | Best effort | 14800 | 在线 |

窗口[0,300001) ms；两个RP初始Bypass。逻辑CPU0/1、RP0=10、RP1=11、NPU=20、Rec=99，控制CPU不参与映射。时间粒度1 ms，所有Trace均为实验epoch相对时间。较小priority数值优先。

平台输入、完整可选实现及映射相关参数在platform_input.json；选中合同在runtime_interface.json的hard_tasks/soft_tasks。Hard基因固定，Soft CPU节点仍在线分配，Soft FPGA目标RP由既有负载均衡规则生成；不以RM覆盖率重新选择Soft实现。

执行/重配置预算来自r22 A及适用历史补充，经验保守预算不冒称WCET，最早必要工作下界不冒称BCET。保留50%计算活动假设；服务参考、计算活动与安全预留分开。RP空闲Bypass静态功耗继续计入。参数来源、各DAG/Buffer/Backend合同均复制在contracts/并由SHA定位，运行不依赖Windows绝对路径。

## 验证与表现

Hard EO响应界503 ms，Hard SAR响应界70598 ms；余量分别59497 ms、4402 ms。每路径初始预算由本候选RTA单独计算，在initial_path_slack.csv中，不把整个Job截止期余量复制到各路径。

两模式均实际执行FFT 8、NMS 5、ImageMake 25个节点实例，M2为0；DPR开始13次、RP0不同功能切换7次。Hard完成9个Job，无截止期违例；Soft完成20/20及5/5。

实际参考反馈模式Soft EO1平均/最大响应972/1993 ms，Soft EO2为3829.8/12093 ms；本窗口两流NPU就绪等待均为0。保守模式Soft响应分别1143.25/1756 ms和7491.8/22810 ms。有限窗口良好表现不证明无限期稳定或板端硬实时性。

simulation_reference/包含两模式的34个Job、314个节点实例、资源区间、JSONL Trace、预测表、路径余量、ledger、NPU/FPGA准入等待、复用预留及AoI/吞吐记录。未读取未来实际时长；只读观测重放已与正式原始窗口的Trace和Job统计逐项相等核验。未重跑30次搜索。

## 板端适用性门禁（重要）

MODEL_EXPERIMENT_READY=true，DEPLOYMENT_APPROVED=false。这是正式冻结的板测候选合同，不是硬件安全认证。

论文模型允许不同RP/NPU并行。deployment_evidence/model_shared_domain_overlaps.csv及overlap_examples.json量化了该Trace中的交叠；现有严格W3全局串行保护不能直接复用并行预测时间线。r22完成帧边界交接证据不等于任意计算并行、活跃Writer期间DPR或NPU+DPR并行证明。

主线②必须按当前实际锁、lease、Buffer、DMA/DDR及核绑定条件复核，再决定板测放行。若改用串行保护，执行Trace和阻塞会变化，不能据本合同的并行RTA宣称硬保证。不得静默修改原始仿真以适应设备。窗口释放4个SAR Job，超过两次的hybrid-bounded缓存与异步归档条件需核对。NPU会话本身不禁止DPR。

## Ubuntu获取后校验与接入

仓库根目录中执行：

```bash
pkg=handoff/chapter4/r22_qha93608_board_candidate_20261231
cd "$pkg"
sha256sum -c SHA256SUMS
python3 -m venv /tmp/r22-qha93608-venv
/tmp/r22-qha93608-venv/bin/python -m pip install -r requirements.txt
/tmp/r22-qha93608-venv/bin/python verify_contract.py --package .
```

verify_contract.py可从任意独立目录执行，使用包内algorithm/源码，进行全部SHA、Schema、DAG资格、映射、RTA/路径预算、能耗重算及Trace身份校验，不调用搜索或完整仿真。不要将包内pickle或外部缓存作为加载前提（本包不含pickle）。

通过校验后，把本包完整目录交给RuntimeManager合同加载器，入口runtime_interface.json，Schema为runtime_interface.schema.json；release_plan.json为精确周期释放计划，不猜测节点映射或路径余量。暂不提供未知主线②CLI的虚构运行命令。应在其现有加载接口指定本JSON，设备保护适配完成前不自动启动硬件。

## 在线模块移植与反馈边界

algorithm/src/model.py、platform.py、runtime_state.py提供状态与资源；runtime.py、hard_schedule.py处理事件、预测、重规划、CPU抢占和设备非抢占；unified_admission.py、unified_runtime.py处理FPGA/NPU统一路径预算与未来Job预留。algorithm/experiments/real_heterogeneous/r22_20261231/feedback.py中的FeedbackRuntime/PhaseAccounting是本轮实际反馈模式的因果实现。

完成事件之后才允许后继就绪、路径余量回收及重规划；超预算按新增超额扣减，不能重复结算；保留在途动作和未来Hard承诺。Soft FPGA复用不产生DPR，但身份检查与设备成本需要由Backend按实况报告。NPU非抢占、不请求Rec；FPGA与NPU逐项接纳并共享同一预算，不允许并行检查各用一份旧余量。

主线②必须提供实际执行完成、CPU服务进度、真实DPR或复用反馈；ReferenceDemand仅是仿真设备的参考执行模型，绝不可用它预知硬件完成时间或提前释放资源。离线优化、RTA和能耗模块仅供复核，无需在板端运行QHA。详见algorithm/source_manifest.json；快照包含必要依赖和相关回归，未包含大规模缓存、虚拟环境或认证凭据。

历史参数中的无反馈/待补证据文字在assumption_annotations.json明确标为历史来源描述，原始platform_input保留溯源；当前接口另外记录已实现的反馈及尚待审核的部署条件。版本以manifest及Git冻结标签解析，不把父提交号冒称发布提交号。
''',encoding='utf-8')
