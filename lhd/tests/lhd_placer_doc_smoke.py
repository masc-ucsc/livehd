#!/usr/bin/env python3
"""The option tables of docs/placer.html name registered options and give the defaults of `lhd list options`."""
import html
import json
from pathlib import Path
import re
import subprocess

listing = subprocess.run(['lhd/lhd', 'list', 'options'], check=True, capture_output=True, text=True).stdout
defaults = {option['name']: option['default'] for option in json.loads(listing)['items']}


def plain(cell):
    return html.unescape(re.sub(r'<[^>]+>', '', cell)).strip()


def codes(cell):
    return [plain(code) for code in re.findall(r'<code>(.*?)</code>', cell, re.DOTALL)]


def registered(name, prefix, first):
    """A name has the prefix of its table, or as a later name of a row the group of the first one, unless it is written in full."""
    group = first.rsplit('.', 1)[0] + '.' if first else prefix
    return next((full for full in (group + name, prefix + name, name) if full in defaults), None)


checked, wrong = 0, []
for table in re.findall(r'<table class="params">(.*?)</table>', Path('docs/placer.html').read_text(), re.DOTALL):
    head = [plain(cell) for cell in re.findall(r'<th scope="col">(.*?)</th>', table, re.DOTALL)]
    if head[1] != 'Registered default':
        continue
    prefix = 'synth.place.' if 'synth.place.' in head[0] else ''
    for row, cell in re.findall(r'<tr><th scope="row">(.*?)</th><td>(.*?)</td>', table, re.DOTALL):
        names, values, first = codes(row), codes(cell) or [plain(cell)], None
        if names[0].startswith('--'):  # an output
            continue
        for i, name in enumerate(names):
            full = registered(name, prefix, first)
            shown = values[0] if len(values) < len(names) else values[i]
            shown = '' if shown in ('(empty)', 'automatic') else shown
            if full is None:
                wrong.append(f'{name}: not an option')
            elif shown != defaults[full]:
                wrong.append(f'{full}: {shown!r} instead of {defaults[full]!r}')
            first = first or full
            checked += 1
assert checked and not wrong, (checked, *wrong)
print(f'placer doc: {checked} defaults ok')
