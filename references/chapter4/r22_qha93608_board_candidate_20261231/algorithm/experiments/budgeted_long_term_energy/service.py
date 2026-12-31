"""Layered cache facade intended for a later QHA integration."""
from __future__ import annotations
from dataclasses import asdict
import json
from pathlib import Path
from experiments.hard_only_multi_job_trace.analytic_energy_bounds import calculate_analytic_power_bounds
from .evaluator import BudgetedEvaluator, EvaluationResult, EvaluationStatus
from src.hard_rta import analyze_hard_task_set

class EvaluationService:
    def __init__(self,cache_dir:Path):
        self.cache_dir=cache_dir; cache_dir.mkdir(parents=True,exist_ok=True)
    def l0(self,tasks,platform,power):
        rta=analyze_hard_task_set(tasks)
        if not rta.schedulable:return {"status":EvaluationStatus.INFEASIBLE.value,"rta":False,"lower_bound_mw":None}
        bounds=calculate_analytic_power_bounds(tasks,power)
        return {"status":EvaluationStatus.BOUND_ONLY.value,"rta":True,"lower_bound_mw":bounds.total_lower_mw,"upper_bound_mw":bounds.total_upper_mw}
    def open(self,tasks,platform,power,*,jobs_per_task=256):
        evaluator=BudgetedEvaluator.create(tasks,platform,power,jobs_per_task=jobs_per_task)
        path=self.cache_dir/f"{evaluator.cache_key}.pkl"
        return (BudgetedEvaluator.load(path) if path.exists() else evaluator),path
    def evaluate(self,evaluator:BudgetedEvaluator,path:Path,*,additional_event_boundaries:int,wall_seconds:float|None=None)->EvaluationResult:
        try:
            result=evaluator.run(additional_event_boundaries,wall_seconds)
        except Exception as exc:
            result=EvaluationResult(EvaluationStatus.ERROR,evaluator.cache_key,evaluator.processed_boundaries,
                evaluator.processed_events,evaluator.previous_time,evaluator.totals,
                None if evaluator.previous_time<=0 else evaluator.totals.total()/evaluator.previous_time,
                observer_seconds=evaluator.observer_seconds,scheduler_seconds=evaluator.scheduler_seconds,
                energy_seconds=evaluator.energy_seconds,message=repr(exc))
        evaluator.save(path)
        (path.with_suffix(".json")).write_text(json.dumps(asdict(result),default=str,indent=2),encoding="utf-8")
        return result

    @staticmethod
    def qha_view(result:EvaluationResult)->dict:
        """Keep exact and provisional incumbents impossible to confuse."""
        return {"status":result.status.value,
                "best_exact_mw":result.long_run_average_mw if result.status is EvaluationStatus.EXACT else None,
                "best_provisional_mw":result.finite_window_average_mw,
                "cache_key":result.cache_key}
