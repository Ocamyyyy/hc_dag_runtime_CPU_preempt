"""Opt-in runtime protocol for unified windows and future-path reservations."""
from src.runtime import RuntimeSimulator


class UnifiedRuntimeSimulator(RuntimeSimulator):
    def initialize(self):
        state=super().initialize()
        state.unified_admission=True
        return state
