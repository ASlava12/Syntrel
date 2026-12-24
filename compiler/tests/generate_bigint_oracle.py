"""Reproducible independent Python-int oracle (not required at runtime)."""
from pathlib import Path
import random
import operator

random.seed(107)
rows = []
ops = {
    "add": operator.add, "sub": operator.sub, "mul": operator.mul,
    "div": operator.floordiv, "mod": operator.mod,
    "and": operator.and_, "or": operator.or_, "xor": operator.xor,
    "eq": operator.eq, "ne": operator.ne, "lt": operator.lt, "le": operator.le,
    "gt": operator.gt, "ge": operator.ge,
}
for bits in (65, 127, 257, 521, 1024, 2048):
    positive = random.getrandbits(bits) | (1 << (bits - 1))
    other = random.getrandbits(max(1, bits // 2)) | 1
    for a, b in ((positive, other), (-positive, other), (positive, -other), (-positive, -other)):
        for name, fn in ops.items():
            x = fn(a, b)
            rows.append((name, str(a), str(b), str(x).lower() if isinstance(x, bool) else str(x)))
    for a in (positive, -positive):
        for n in (0, 1, 63, bits, bits + 73):
            rows.append(("shl", str(a), str(n), str(a << n)))
            rows.append(("shr", str(a), str(n), str(a >> n)))
        rows.append(("neg", str(a), "-", str(-a)))
        rows.append(("not", str(a), "-", str(~a)))
Path(__file__).with_name("bigint_oracle.tsv").write_text(
    "# Python 3 int oracle: operation, operand a, operand b, result\n"
    + "".join("\t".join(row) + "\n" for row in rows),
    encoding="utf-8",
)
