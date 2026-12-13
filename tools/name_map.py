"""Name the game's virtual functions using the GameCube decomp as a reference.

Xbox side: PSO's constructors store a virtual table at [object] and a pointer to the class name
at [object + 4], so each table can be tied to its class by name.
GameCube side: https://github.com/zeroz41/pso-decomp declares every class with its virtual
functions in table order.

Run from the repo root, after the SDK's disasm step:
    .venv\\Scripts\\python tools\\name_map.py <path to a pso-decomp clone>

Writes two files to gen\\:
    names.json    {address: name}, the format of the SDK's merge_names.py --names-json
    vtables.txt   every identified class, its table and its functions, for reading
                  ("?" marks a guess: the Xbox and GameCube tables differ, so check it)
"""

import argparse
import bisect
import json
import re
import struct
from collections import Counter, defaultdict
from pathlib import Path

from capstone import CS_ARCH_X86, CS_MODE_32, Cs
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG

# ---------------------------------------------------------------- GameCube side

CLASS = re.compile(r"^[ \t]*(?:class|struct)\s+(\w+)\s*(?::([^;{]*))?\{", re.M)
METHOD = re.compile(r"(virtual\s+)?(?:[\w:<>,]+[\s*&]+)*?(~?\w+)\s*\(([^()]*(?:\([^()]*\)[^()]*)*)\)\s*(?:const)?\s*(?:=\s*0)?\s*$")


def strip_comments(text):
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", "", text)
    return re.sub(r"^[ \t]*#(?:[^\n\\]|\\.|\\\n)*", "", text, flags=re.M)


def class_members(text, start):
    """Split a class body (text after its '{') into declarations, dropping function bodies."""
    depth, piece, pieces = 0, "", []
    for c in text[start:]:
        if c == "{":
            if depth == 0:
                pieces.append(piece)
                piece = ""
            depth += 1
        elif c == "}":
            if depth == 0:
                break
            depth -= 1
        elif depth == 0:
            if c == ";":
                pieces.append(piece)
                piece = ""
            else:
                piece += c
    return [re.sub(r"\b(?:public|protected|private)\s*:", "", p).strip() for p in pieces]


def arg_count(args):
    args = args.strip()
    return 0 if args in ("", "void") else args.count(",") + 1


def read_decomp(root):
    """Return {class: (bases, [(method, arg count, is virtual)])} and {class: table slot count}."""
    classes = {}
    for path in sorted(root.glob("include/**/*.h")) + sorted(root.glob("src/**/*.[ch]*")):
        text = strip_comments(path.read_text(encoding="utf-8", errors="ignore"))
        for m in CLASS.finditer(text):
            bases = [b.split()[-1] for b in (m[2] or "").split(",") if b.strip()]
            methods = []
            for piece in class_members(text, m.end()):
                f = METHOD.match(" ".join(piece.split()))
                if f:
                    methods.append((f[2], arg_count(f[3]), bool(f[1])))
            if m[1] not in classes or len(methods) > len(classes[m[1]][1]):
                classes[m[1]] = (bases, methods)

    # A CodeWarrior table starts with two words that aren't functions.
    symbols = (root / "config/GPOE8P/psov3/symbols.txt").read_text()
    sizes = {m[1]: int(m[2], 16) // 4 - 2
             for m in re.finditer(r"^__vt__\d+(\w+) = .*size:0x(\w+)", symbols, re.M)}
    return classes, sizes


def slots_of(name, classes):
    """The class's table as [(owner, method, arg count)], in the order Visual C++ lays it out."""
    if name not in classes:
        return []
    bases, methods = classes[name]
    slots = list(slots_of(bases[0], classes)) if bases else []
    inherited = len(slots)
    if slots and slots[0][1] == "~":
        slots[0] = (name, "~", 0)  # every class gets its own destructor
    for method, args, virtual in methods:
        if method.startswith("~"):
            method = "~"
        for i, (_, other, other_args) in enumerate(slots):
            if (method, args) == (other, other_args):
                slots[i] = (name, method, args)
                break
        else:
            if virtual:
                slots.append((name, method, args))

    # Visual C++ puts a class's new overloads together, at the first one's place, last one first.
    new, ordered = slots[inherited:], []
    for slot in new:
        if slot not in ordered:
            ordered += [s for s in reversed(new) if s[1] == slot[1]]
    return slots[:inherited] + ordered


# -------------------------------------------------------------------- Xbox side

class Xbe:
    def __init__(self, path):
        self.data = path.read_bytes()
        base = self.word_at(0x104)
        table = self.word_at(0x120) - base
        self.sections = []
        for i in range(self.word_at(0x11C)):
            start, _, pos, size = struct.unpack_from("<4I", self.data, table + i * 56 + 4)
            self.sections.append((start, pos, size))
        self.text = self.sections[0]

    def word_at(self, pos):
        return struct.unpack_from("<I", self.data, pos)[0]

    def pos(self, address):
        for start, pos, size in self.sections:
            if start <= address < start + size:
                return address - start + pos
        return None

    def word(self, address):
        pos = self.pos(address)
        return None if pos is None else self.word_at(pos)

    def is_code(self, address):
        return address is not None and self.text[0] <= address < self.text[0] + self.text[2]

    def class_name(self, address):
        pos = self.pos(address) if address and not self.is_code(address) else None
        m = re.compile(rb"(T[A-Za-z0-9_]{3,60})\0").match(self.data, pos) if pos else None
        return m[1].decode() if m else None


def find_tables(xbe, functions):
    """Return {table: Counter of class names} and every table address seen."""
    names, tables = defaultdict(Counter), set()
    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True

    for start, end in functions:
        if not xbe.is_code(start):
            continue
        pos = xbe.pos(start)
        loaded = {}                          # register -> class name it points to
        stores = defaultdict(lambda: ([], []))  # (register, offset) -> tables, names stored there

        def finish(key):
            found_tables, found_names = stores.pop(key)
            # An inlined base constructor stores its own table and name first.
            if len(found_tables) == len(found_names):
                for t, n in zip(found_tables, found_names):
                    names[t][n] += 1

        for ins in md.disasm(xbe.data[pos:pos + end - start], start):
            ops = ins.operands
            if ins.mnemonic == "mov" and ops[0].type == X86_OP_MEM and ops[0].size == 4:
                mem = ops[0].mem
                if mem.base and not mem.index:
                    key = (ins.reg_name(mem.base), mem.disp)
                    name_key = (key[0], mem.disp - 4)
                    value = ops[1].imm if ops[1].type == X86_OP_IMM else None
                    if value is not None and not xbe.is_code(value) and xbe.is_code(xbe.word(value)):
                        tables.add(value)
                        stores[key][0].append(value)
                    name = xbe.class_name(value) if value else \
                        loaded.get(ins.reg_name(ops[1].reg)) if ops[1].type == X86_OP_REG else None
                    if name:
                        stores[name_key][1].append(name)
                continue

            changed = {"eax", "ecx", "edx"} if ins.mnemonic == "call" else \
                {ins.reg_name(r) for r in ins.regs_access()[1]}
            for reg in changed:
                loaded.pop(reg, None)
                for key in [k for k in stores if k[0] == reg]:
                    finish(key)
            if ins.mnemonic == "mov" and ops[0].type == X86_OP_REG:
                reg, name = ins.reg_name(ops[0].reg), None
                if ops[1].type == X86_OP_MEM and not ops[1].mem.base and not ops[1].mem.index:
                    name = xbe.class_name(xbe.word(ops[1].mem.disp & 0xFFFFFFFF))
                elif ops[1].type == X86_OP_IMM:
                    name = xbe.class_name(ops[1].imm & 0xFFFFFFFF)
                if name:
                    loaded[reg] = name
        for key in list(stores):
            finish(key)
    return names, tables


def table_entries(xbe, table, starts):
    """The functions in a table: up to the next known table or the first word that isn't code."""
    i = bisect.bisect_right(starts, table)
    limit = starts[i] if i < len(starts) else 1 << 32
    entries = []
    while table < limit and xbe.is_code(xbe.word(table)):
        entries.append(xbe.word(table))
        table += 4
    return entries


# ------------------------------------------------------------------------ Match

def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("decomp", type=Path, help="path to a pso-decomp clone")
    ap.add_argument("--xbe", type=Path, default="private/disc/default.xbe")
    ap.add_argument("--functions", type=Path, default="sdk/tools/disasm/output/functions.json")
    ap.add_argument("--out", type=Path, default="gen")
    args = ap.parse_args()

    xbe = Xbe(args.xbe)
    functions = sorted((int(f["start"], 16), int(f["end"], 16)) for f in json.loads(args.functions.read_text()))
    classes, gc_sizes = read_decomp(args.decomp)
    found, tables = find_tables(xbe, functions)
    starts = sorted(tables)

    listing, owners, users = [], defaultdict(set), defaultdict(set)
    status = Counter()
    tables_per_class = Counter(v.most_common(1)[0][0] for v in found.values())
    for table, votes in sorted(found.items()):
        name = votes.most_common(1)[0][0]
        entries = table_entries(xbe, table, starts)
        slots = slots_of(name, classes)
        if len(votes) > 1:
            state = "unclear: " + ", ".join(votes)
        elif not slots:
            state = "not in the decomp"
        elif tables_per_class[name] > 1:
            state = "unclear: several tables use this name"
        elif len(slots) != gc_sizes.get(name, len(slots)):
            state = f"header gives {len(slots)} functions, GameCube table has {gc_sizes[name]}"
        elif len(slots) != len(entries):
            state = f"GameCube has {len(slots)} functions, Xbox has {len(entries)}"
        else:
            state = "match"
            for address, (owner, method, _) in zip(entries, slots):
                owners[address].add((owner, method))
                users[address].add(name)
        status[re.sub(r"\d+|: .*", "", state)] += 1
        listing.append((name, table, state, entries, slots))

    # Visual C++ merges functions with identical code, so one address can stand for many. Skip those.
    single = {a: next(iter(o)) for a, o in owners.items() if len(o) == 1}
    repeats = Counter(single.values())
    names = {}
    for address, (owner, method) in single.items():
        # One name on several addresses: some Xbox classes have their own version where the
        # GameCube class inherits. Give it to the class that uses it, or skip it if several do.
        if repeats[owner, method] > 1 and owner not in users[address]:
            if len(users[address]) > 1:
                continue
            owner = next(iter(users[address]))
        names[address] = f"{owner}_{'dtor' if method == '~' else method}"

    args.out.mkdir(exist_ok=True)
    (args.out / "names.json").write_text(json.dumps({f"0x{a:08X}": names[a] for a in sorted(names)}, indent=1))
    with open(args.out / "vtables.txt", "w") as f:
        for name, table, state, entries, slots in sorted(listing):
            f.write(f"{name}  0x{table:08X}  ({state})\n")
            for i, address in enumerate(entries):
                label = "{}::{}".format(*slots[i][:2]) if i < len(slots) else ""
                if state != "match":
                    label += "?"
                shared = f"  [shared by {len(owners[address])}]" if len(owners.get(address, ())) > 1 else ""
                f.write(f"  +0x{i * 4:03X}  sub_{address:08X}  {names.get(address, label)}{shared}\n")
            f.write("\n")

    for state, count in status.most_common():
        print(f"{count:5}  {state}")
    print(f"{len(names)} functions named, {len(owners) - len(names)} skipped because several classes share them")


if __name__ == "__main__":
    main()
