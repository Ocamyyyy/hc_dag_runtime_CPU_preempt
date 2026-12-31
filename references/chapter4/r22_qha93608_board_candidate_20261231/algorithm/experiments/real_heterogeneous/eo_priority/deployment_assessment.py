"""Post-selection finite-trace evidence; never a search score or RM filter."""


def assess(mixed, trace, *, rta_proven):
    kinds = {row['label'][0] for row in trace
             if row.get('label') and row['end'] > row['start']}
    checks = {
        'hard_rta_proven': rta_proven is True,
        'cpu_computation_observed': 'cpu' in kinds,
        'rp_computation_observed': 'fpga' in kinds,
        'npu_computation_observed': 'npu' in kinds,
        'different_rm_switch_observed': any(
            n > 0 for n in mixed['rm_switches_between_compute_instances'].values()),
        'soft_job_completed': bool(mixed['soft_completions']),
        'hard_job_completed': bool(mixed['hard_completions']),
        'no_observed_hard_deadline_miss': not mixed['hard_misses'],
        'requested_horizon_complete': mixed['ticks'] >= mixed['requested_ticks'],
    }
    return {
        'protocol': 'EO15_UNCONSTRAINED_DEPLOYMENT_V1',
        'checks': checks,
        'finite_model_evidence_pass': all(checks.values()),
        'four_rm_coverage_required': False,
        'used_for_search_feedback': False,
        'soft_reuse_batches_observed': mixed['soft_reuse_batches'],
        'scope': 'MODEL_CANDIDATE_NOT_BOARD_CERTIFICATION_OR_LONG_TERM_EXACT',
    }
