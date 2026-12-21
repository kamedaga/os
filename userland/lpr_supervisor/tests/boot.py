"""Supervisorの起動・障害試験を実際のセッション管理経路で実行する。"""
from pathlib import Path
import runpy

if __name__ == "__main__":
    runpy.run_path(str(Path(__file__).resolve().parents[2] / "sessiond/tests/boot.py"),
                   run_name="__main__")
