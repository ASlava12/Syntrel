"""Repeat the pinned profile checks on independently installed interpreters.

Example:
  python3 research/final_syntax/check_unicode_hosts.py python3 python3.12 python3.10
Each child runner uses a temporary installation and removes it on exit.
"""
import argparse
import json
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("interpreters",nargs="+")
    args=parser.parse_args()
    if len(args.interpreters)<2:
        parser.error("provide at least two Python interpreter executables")
    report_path=HERE/"unicode-results.json"
    hosts=[]
    baseline=None
    for executable in args.interpreters:
        subprocess.run([str(HERE/"run-check.sh"),"--unicode"],
                       env=dict(os.environ,PYTHON=executable),check=True)
        report=json.loads(report_path.read_text())
        if report["failures"]:
            raise AssertionError(f"Unicode checks failed for {executable}")
        if baseline is None:
            baseline=report
        elif (report["result_sha256"],report["table_sha256"]) != (
                baseline["result_sha256"],baseline["table_sha256"]):
            raise AssertionError(f"Unicode profile outcomes differ for {executable}")
        version=subprocess.check_output([executable,"-c","import platform; print(platform.python_version())"],
                                        text=True).strip()
        hosts.append(dict(python=version,host_unicode=report["host_unicode"],
                          normalization_backend=report["normalization_backend"],
                          result_sha256=report["result_sha256"],table_sha256=report["table_sha256"]))
    report_path.write_text(json.dumps(baseline,ensure_ascii=True,indent=2)+"\n")
    result=dict(profile=baseline["profile"],hosts=hosts,identical=True)
    (HERE/"unicode-cross-host.json").write_text(json.dumps(result,indent=2)+"\n")
    print("Cross-host Unicode profile:",[(host["python"],host["host_unicode"]) for host in hosts])


if __name__=="__main__":
    main()
