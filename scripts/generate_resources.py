#!/usr/bin/env python3
"""Prepare embedded HTTP resources without requiring a build system or network."""
import argparse
import hashlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RESOURCES = {
    'http_help': 'docs/http-help.html',
    'openapi_json': 'docs/openapi.json',
    'api_ui': 'docs/api-ui.html',
    'swagger_ui_js': 'third_party/swagger-ui/swagger-ui-bundle.js',
    'swagger_ui_css': 'third_party/swagger-ui/swagger-ui.css',
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output-dir', type=Path, required=True)
    args = parser.parse_args()
    version = (ROOT / 'VERSION').read_text().strip()
    lines = ['#pragma once', '#if defined(__GNUC__) || defined(__clang__)',
             '#pragma GCC diagnostic push', '#pragma GCC diagnostic ignored "-Woverlength-strings"',
             '#endif']
    for name, file in RESOURCES.items():
        text = (ROOT / file).read_text(encoding='utf-8').replace('@VERSION@', version)
        if name in ('http_help', 'openapi_json', 'api_ui'):
            args.output_dir.mkdir(parents=True, exist_ok=True)
            (args.output_dir / Path(file).name).write_text(text, encoding='utf-8')
        delimiter = 'XS_' + hashlib.sha256(name.encode() + text.encode()).hexdigest()[:10]
        assert ')' + delimiter + '"' not in text
        lines.append(f'inline constexpr const char* {name} = R"{delimiter}({text}){delimiter}";')
    lines.extend(['#if defined(__GNUC__) || defined(__clang__)', '#pragma GCC diagnostic pop', '#endif', ''])
    args.output_dir.mkdir(parents=True, exist_ok=True)
    with (args.output_dir / 'resources.hpp').open('w', encoding='utf-8', newline='\n') as file:
        file.write('\n'.join(lines))


if __name__ == '__main__':
    main()
