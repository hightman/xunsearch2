#!/usr/bin/env python3
"""Check selected-Xapian dependency discovery with isolated install layouts."""
import argparse
from pathlib import Path
import shlex
import subprocess
import tempfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('source', type=Path)
p.add_argument('--xapian-config', required=True, type=Path)
args = p.parse_args()
source = args.source.resolve()
config = args.xapian_config.resolve()

def flags(option):
    return shlex.split(subprocess.check_output([str(config), option], text=True))

def directories(values, prefix):
    result = []
    for i, value in enumerate(values):
        if value == prefix and i + 1 < len(values): result.append(Path(values[i + 1]))
        elif value.startswith(prefix) and value != prefix: result.append(Path(value[len(prefix):]))
    return result

includes = directories(flags('--cxxflags'), '-I')
libs = directories(shlex.split(subprocess.check_output([str(config), '--libs', '--static'], text=True)), '-L')
xapian_include = next(d for d in includes if (d / 'xapian.h').is_file())
xapian_lib = next(d for d in libs if any(d.glob('libxapian.*')))
scws_lib = next(d for d in libs if any(d.glob('libscws2.*')))
scws_include = next(d for d in [scws_lib / '../include', scws_lib / '../../include', *includes]
                    if (d / 'scws2.h').is_file())

with tempfile.TemporaryDirectory(prefix='xs2-configure-') as directory:
    root = Path(directory)
    checks = []
    def provider(name, shared=False, libsub='lib', headers=True, fake=None, dependencies=True, private=False, split_flags=False, absolute=False):
        engine = root / name / 'engine'
        tokenizer = engine if shared else root / name / 'tokenizer'
        for d in {engine / 'include', engine / 'lib', tokenizer / libsub, tokenizer / 'include', engine / 'bin'}:
            d.mkdir(parents=True, exist_ok=True)
        if fake is None:
            for name in ['xapian.h', 'xapian']:
                (engine / 'include' / name).symlink_to(xapian_include / name)
        else:
            (engine / 'include/xapian.h').write_text(fake)
        for lib in xapian_lib.glob('libxapian.*'):
            if lib.is_file(): (engine / 'lib' / lib.name).symlink_to(lib.resolve())
        for lib in scws_lib.glob('libscws2.*'):
            if lib.is_file(): (tokenizer / libsub / lib.name).symlink_to(lib.resolve())
        if headers:
            for header in scws_include.glob('*.h'):
                (tokenizer / 'include' / header.name).symlink_to(header.resolve())
        gap = ' ' if split_flags else ''
        main = f'-L{gap}{engine}/lib -lxapian'
        dependency = f'-L{gap}{tokenizer}/{libsub} -lscws2 -lz'
        if absolute:
            library = next((tokenizer / libsub / file) for file in
                           ('libscws2.dylib', 'libscws2.so', 'libscws2.a')
                           if (tokenizer / libsub / file).is_file())
            dependency = str(library) + ' -lz'
        complete = main + (' ' + dependency if dependencies else '')
        script = engine / 'bin/xapian-config'
        script.write_text('#!/bin/sh\ncase "$1" in\n --cxxflags) printf "%s\\n" ' +
                          shlex.quote(f'-I{gap}{engine}/include') + ' ;;\n --libs)\n' +
                          ('  case " $* " in *" --static "*) printf "%s\\n" ' + shlex.quote(complete) +
                           ' ;; *) printf "%s\\n" ' + shlex.quote(main) + ' ;; esac\n' if private else
                           '  printf "%s\\n" ' + shlex.quote(complete) + '\n') + ' ;;\n *) exit 1 ;;\nesac\n')
        script.chmod(0o755)
        return engine, tokenizer

    def check(name, engine=None, expected=None, header=None):
        build = root / ('check-' + name); build.mkdir()
        command = [str(source / 'configure')]
        if engine: command.append('--with-xapian=' + str(engine))
        else: command.append('XAPIAN_CONFIG=' + str(config))
        result = subprocess.run(command, cwd=build, capture_output=True, text=True)
        output = result.stdout + result.stderr
        if expected:
            assert result.returncode and expected in output, (name, output[-7000:])
        else:
            assert result.returncode == 0, (name, output[-7000:])
            if header:
                assert f'XS_SCWS2_CPPFLAGS = -I{header.resolve()}' in (build / 'Makefile').read_text(), name
        checks.append(name)
        print('PASS:', name, flush=True)

    check('installed')
    engine, tokenizer = provider('common', shared=True)
    check('shared-arbitrary-prefix', engine, header=tokenizer / 'include')
    for layout in ['lib', 'lib64', 'lib/target-triplet']:
        engine, tokenizer = provider('separate-' + layout.replace('/', '-'), libsub=layout)
        check('separate-' + layout.replace('/', '-'), engine, header=tokenizer / 'include')
    for name, options in [('split-flags', {'split_flags': True}), ('absolute-library', {'absolute': True})]:
        engine, tokenizer = provider(name, **options)
        check(name, engine, header=tokenizer / 'include')
    engine, tokenizer = provider('private', private=True)
    check('private-dependency-flags', engine, header=tokenizer / 'include')
    engine, _ = provider('missing-header', headers=False)
    check('missing-header', engine, expected='cannot find scws2.h')
    engine, _ = provider('no-dependency', dependencies=False)
    check('no-dependency', engine, expected='reports no scws2 dependency')
    engine, _ = provider('ordinary', fake='namespace Xapian { class QueryParser {}; class TermGenerator {}; }\n')
    check('ordinary-xapian-api', engine, expected='ordinary Xapian is not supported')
    disabled = '''
namespace Xapian {
class QueryParser { public:
 enum { SYNONYM_GLOBAL=1, SYNONYM_MULTIWORD=2 };
 void set_scws2_scale(double) {} void set_syn_scale(double) {}
 void set_synonym_flags(unsigned) {} void clear() {}
 void set_scws2(void*) { throw 1; } void* get_scws2() { throw 1; }
};
class TermGenerator { public:
 void load_scws2() {} void set_scws2(void*) { throw 1; } void* get_scws2() { throw 1; }
};
}
#define XAPIAN_HAS_INMEMORY_BACKEND 1
'''
    engine, _ = provider('disabled', fake=disabled)
    check('patched-but-disabled', engine, expected='scws2 is disabled or its contexts cannot be used')
    help_text = subprocess.check_output([str(source / 'configure'), '--help'], text=True)
    assert '--with-scws2' not in help_text
    assert 'SCWS2_LIBS' not in help_text and 'SCWS2_CFLAGS' not in help_text
    print(f'{len(checks)} configure checks passed; scws2 is selected only by Xapian')
