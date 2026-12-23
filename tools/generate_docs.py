"""Draw every figure of the documents and set the figure numbers.

python tools/generate_docs.py            write docs/assets/*.svg and everything else that is
                                         generated: wiring lists, memory tables, numbers
python tools/generate_docs.py --check    stop when one of these files is out of date

The drawings are functions in tools/figures_*.py, each file with a dictionary DRAWINGS
from the name of the SVG to its function. figures.py is the drawing library and
memory_docs.py draws the memory figures from docs/memory/.
This file is the same in the Client and the Gateway repository.
"""
from importlib import import_module
from pathlib import Path

import figures
import memory_docs


def main():
    drawings = {}
    for file in sorted(Path(__file__).parent.glob("figures_*.py")):
        drawings.update(import_module(file.stem).DRAWINGS)
    for name in figures.numbers():
        if not name.startswith("memory-"):
            drawings.pop(name)()
    if drawings:
        raise SystemExit(f"Drawn but in no document: {', '.join(drawings)}")
    memory_docs.draw()
    figures.number_texts()


if __name__ == "__main__":
    main()
