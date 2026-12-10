#!/usr/bin/env python3
"""Odd patch numbers are development versions; even patches are releases."""
import re


def parse(text):
    if not re.fullmatch(r'(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)', text):
        raise ValueError('version must be major.minor.patch without leading zeroes')
    return tuple(map(int, text.split('.')))


def select(current, requested=None):
    old = parse(current)
    if old[2] % 2 != 1:
        raise ValueError('working version must have an odd development patch number')
    target = parse(requested) if requested is not None else (old[0], old[1], old[2] + 1)
    if target <= old or target[2] % 2:
        raise ValueError('release version must be newer and have an even patch number')
    return '.'.join(map(str, target))


def development(released):
    major, minor, patch = parse(released)
    if patch % 2:
        raise ValueError('expected an even release version')
    return f'{major}.{minor}.{patch + 1}'
