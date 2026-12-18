"""Combine complete independent finish-time pools and canonically renumber groups."""
import argparse
import csv
from datetime import datetime
from hashlib import sha256
from pathlib import Path


def write(wave_files,output):
    parents=[]
    base=None
    for file in wave_files:
        with Path(file).open(encoding="utf-8-sig",newline="") as stream:
            data={}
            for r in csv.DictReader(stream):
                name=r["wellen_code"]
                time=datetime.fromisoformat(r["group_finish_time"]).isoformat(sep=" ",timespec="seconds")
                if name in data:raise ValueError("Duplicate wave")
                data[name]=(r["group"],time)
        times={w:t for w,(g,t) in data.items()}
        if base is not None and base!=times:raise ValueError("Per-wave finish times differ")
        base=times;parents.append(data)
    clocks=sorted(set(base.values()))
    if len(clocks)!=len(parents):raise ValueError("Provide one parent per chronological finish")
    combined={};first=1
    for clock,parent in zip(clocks,parents):
        group_names=sorted({g for g,t in parent.values() if t==clock})
        numbering={g:first+i for i,g in enumerate(group_names)}
        first+=len(group_names)
        for w,(g,t) in parent.items():
            if t==clock:combined[w]=(numbering[g],t)
    output=Path(output)
    output.parent.mkdir(parents=True,exist_ok=True)
    with output.open("w",encoding="utf-8",newline="") as out:
        writer=csv.writer(out,lineterminator="\n")
        writer.writerow(["wellen_code","group","group_finish_time"])
        for w in sorted(combined):writer.writerow([w,*combined[w]])
    return sha256(output.read_bytes()).hexdigest()


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("--parents",nargs="+",required=True,type=Path)
    p.add_argument("--output",required=True,type=Path)
    args=p.parse_args()
    print(write(args.parents,args.output))
