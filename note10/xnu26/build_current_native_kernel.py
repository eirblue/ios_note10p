"""Produce one complete current native-selected research kernel, with a direct link.

No historical objects, forced candidate archive, partial proof merge or device route.
"""
import argparse
import base64
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys

import build_native_bootstrap_selection as bootstrap
import current_native_kernel as native
from prepare_native_bootstrap_selection import ROOT, COMMIT

PRIVATE = ROOT / 'note10/private'
JOB = 'current-native-selected-link'
WORKFLOW = '.github/workflows/note10-current-native-selected-link.yml'
LEAF_WORKFLOW = '.github/workflows/note10-exynos-leaf-bootstrap-pc.yml'
CHECKED_WORKFLOW = '.github/workflows/note10-exynos-checked-ptpage-pc.yml'
STORAGE_WORKFLOW = '.github/workflows/note10-iostorage-final-link-pc.yml'
MOCKFS_WORKFLOW = '.github/workflows/note10-v340-xnu-mockfs-base.yml'
IOS16_WORKFLOW = '.github/workflows/note10-v342-xnu-ios16-root.yml'
LIBDISPATCH = '2361ffb78a76f7ee488cd052eb0bc5c767118bf9'
CASE_IDS = ('test_current_inventory_resolves_owner_and_generated_identity',
            'test_current_context_rejects_stale_candidate_and_partial_objects',
            'test_direct_native_link_uses_current_filelist_and_reports_failure')


def ci_context(leaf=False, checked=False, storage=False, owned_ram_factory=False, genuine_block_driver=False, mockfs_root=False, ios16_root=False):
    __import__('phase1_genuine_block_driver_native').mode(genuine_block_driver,owned_ram_factory)
    result = {k: os.environ.get(k, '') for k in ('GITHUB_SHA', 'GITHUB_RUN_ID', 'GITHUB_RUN_ATTEMPT',
        'GITHUB_JOB', 'GITHUB_WORKFLOW_REF', 'GITHUB_WORKFLOW_SHA', 'GITHUB_REPOSITORY')}
    workflow = '.github/workflows/note10-v266-genuine-block-driver.yml' if genuine_block_driver else '.github/workflows/note10-v264-native-capture-receipt.yml' if owned_ram_factory else STORAGE_WORKFLOW if storage else IOS16_WORKFLOW if ios16_root else MOCKFS_WORKFLOW if mockfs_root else (CHECKED_WORKFLOW if checked else (LEAF_WORKFLOW if leaf else WORKFLOW))
    if (not re.fullmatch('[0-9a-f]{40}', result['GITHUB_SHA']) or
        result['GITHUB_WORKFLOW_SHA'] != result['GITHUB_SHA'] or result['GITHUB_JOB'] != ('v266-genuine-block-driver' if genuine_block_driver else 'v264-native-capture-receipt' if owned_ram_factory else JOB) or
        result['GITHUB_REPOSITORY'] != 'eirblue/ios_note10p' or
        not result['GITHUB_WORKFLOW_REF'].startswith('eirblue/ios_note10p/' + workflow + '@') or
        any(not re.fullmatch('[1-9][0-9]*', result[k]) for k in ('GITHUB_RUN_ID', 'GITHUB_RUN_ATTEMPT'))):
        raise ValueError('exact current source/workflow/run/attempt/job required')
    if storage and (sys.platform != 'darwin' or os.environ.get('GITHUB_ACTIONS') != 'true' or
                    os.environ.get('GITHUB_EVENT_NAME') != 'workflow_dispatch' or result['GITHUB_RUN_ATTEMPT'] != '1' or
                    result['GITHUB_WORKFLOW_REF'] != 'eirblue/ios_note10p/' + workflow + '@refs/heads/main' or
                    os.environ.get('N10_EXPECTED_SOURCE_HEAD') != result['GITHUB_SHA']):
        raise ValueError('exact reviewed storage workflow first attempt required')
    return result


def prior_pass_authorization(ci):
    if os.environ.get('N10_BUILD_ONLY', 'false') == 'false':
        return None
    raw = os.environ.get('N10_PASSED_BATCH_CONTEXT_B64', '')
    if os.environ.get('N10_BUILD_ONLY') != 'true' or len(raw) > 16384:
        raise ValueError('Root-bound retained PASS context required for build-only')
    record = json.loads(base64.b64decode(raw, validate=True))
    required = {'accepted', 'current_source_commit', 'passed_source_commit', 'run_id', 'attempt',
                'result_sha256', 'test_sources_sha256', 'passed_case_ids'}
    expected = {n: native.file_sha(ROOT / 'note10/xnu26' / n)
                for n in ('current_native_kernel.py', 'test_current_native_kernel.py')}
    if (set(record) != required or record['accepted'] is not True or
        record['current_source_commit'] != ci['GITHUB_SHA'] or
        not re.fullmatch('[0-9a-f]{40}', record['passed_source_commit']) or
        any(type(record[k]) is not int or record[k] < 1 for k in ('run_id', 'attempt')) or
        not re.fullmatch('[0-9a-f]{64}', record['result_sha256']) or
        record['test_sources_sha256'] != expected or record['passed_case_ids'] != list(CASE_IDS)):
        raise ValueError('actual retained PASS must be bound by Root to unchanged test sources and this build head')
    return record


def generated_inputs(private):
    records = {}
    for filename, default_component in (('native-mig-result.json', 'osfmk'), ('native-extra-result.json', None)):
        report = json.loads((private / filename).read_text())
        if default_component and report.get('all_passed') is not True:
            raise ValueError('current native MIG declarations incomplete')
        for row in report['generated_sources']:
            key = (row.get('component', default_component), row['selected_name'])
            if key in records:
                raise ValueError('duplicate generator ownership')
            records[key] = dict(row, path=str(private / row['source']))
    return records


def collect_evidence(private, output):
    """New receipts, logs, generated config and objects only; no SDK/source dump."""
    if not private.exists():
        return
    for path in private.rglob('*'):
        relative = path.relative_to(private)
        wanted = (path.suffix in ('.json', '.log', '.o') or
                  (relative.parts[0] == 'configured' and (path.name == 'Makefile' or path.suffix == '.h')))
        if path.is_file() and not path.is_symlink() and wanted:
            dest = output / 'production' / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(path, dest)


def aliases_for_current(source, rows, output, *, memdev_current=None, memdev_observation=None,
                        fetch_current=None, fetch_observation=None, nub_current=None, nub_observation=None):
    from audit_link_inputs import symbols
    paths = [row['object_path'] for row in rows]
    raw = bootstrap.run(['xcrun', 'nm', '-g', *paths], ROOT, output / 'current-object-symbols.log')
    defined, references = symbols(raw.decode())
    if memdev_current is not None:
        import phase1_memdev_kernel_integration as memdev_scope
        memdev_scope.bind_providers(memdev_current, rows, defined, references, memdev_observation)
    unresolved = set(references) - set(defined)
    aliases, pins = {}, {}
    for path in sorted((source / 'config').glob('*.exports')):
        if not re.fullmatch(r'[^.]+(?:\.arm64)?\.exports', path.name):
            continue
        for line in path.read_text().splitlines():
            pair = line.split('#', 1)[0].strip()
            if pair.count(':') != 1:
                continue
            name, implementation = [s.strip() for s in pair.split(':')]
            if not all(re.fullmatch(r'[_A-Za-z][_A-Za-z0-9$]*', s) for s in (name, implementation)):
                continue
            if name not in unresolved or implementation not in defined:
                continue
            if name in aliases and aliases[name] != implementation:
                raise ValueError('ambiguous real export alias')
            aliases[name] = implementation
            pins[path.relative_to(source).as_posix()] = native.file_sha(path)
    if fetch_current is not None:
        from prepare_user_exception_fetch import bind_symbol_origins
        bind_symbol_origins(fetch_current, rows, defined, references, aliases, fetch_observation)
    if nub_current is not None:
        from phase1_readonly_ram_block_device import bind_origins
        bind_origins(nub_current, rows, defined, references, aliases, pins, nub_observation)
    from phase1_owned_ram_kernel_integration import enabled as factory_enabled, bind_origins as factory_origins
    if nub_current is not None and factory_enabled(nub_current):
        factory_origins(nub_current,rows,defined,references,aliases,nub_observation['owned_ram_factory_link'],source_exports=pins)
    raw_alias = output / 'current-aliases.exports'
    raw_alias.write_text(''.join(a + ':' + b + '\n' for a, b in sorted(aliases.items())))
    result = output / 'current-aliases.exp'
    bootstrap.run(['/bin/sh', source / 'config/generate_linker_aliases.sh', result, raw_alias],
                  ROOT, output / 'alias-generation.log')
    return result, dict(aliases=aliases, source_exports_sha256=pins,
                        generated_aliases_sha256=native.file_sha(result))


def intrinsic_kernel_result(path, symbols_text, undefined, *, leaf=False, pool_bytes=163840):
    """Collect this producer's new link output once, not a standalone reader."""
    raw = path.read_bytes()
    if len(raw) < 32:
        raise ValueError('truncated produced kernel')
    magic, cpu, subtype, kind, count, size, flags, reserved = struct.unpack_from('<8I', raw)
    if (magic, cpu, subtype, kind) != (0xfeedfacf, 0x100000c, 0, 2) or count > 4096 or size > len(raw) - 32:
        raise ValueError('plain arm64 executable link output required')
    offset, entry, segments = 32, None, []
    pools=[]
    for _ in range(count):
        if offset + 8 > 32 + size:
            raise ValueError('truncated load command')
        cmd, length = struct.unpack_from('<II', raw, offset)
        if length < 8 or offset + length > 32 + size:
            raise ValueError('invalid load command')
        if cmd in (0xc, 0x80000018, 0x8000001f):
            raise ValueError('dynamic kernel dependency not supported')
        if cmd == 0x19:
            if length < 72:
                raise ValueError('truncated segment')
            name = raw[offset + 8:offset + 24].split(b'\0')[0].decode('ascii')
            va, span, fileoff, filesize, maximum, initial = struct.unpack_from('<QQQQII', raw, offset + 24)
            if filesize > span or fileoff + filesize > len(raw) or (initial & 6) == 6:
                raise ValueError('invalid produced segment')
            segments.append(dict(name=name, virtual_address=va, virtual_size=span,
                                 file_offset=fileoff, file_size=filesize, initial_protection=initial))
            if leaf:
                nsects=struct.unpack_from('<I',raw,offset+64)[0]
                if length!=72+80*nsects:raise ValueError('new kernel section bounds differ')
                for i in range(nsects):
                    section=struct.unpack_from('<16s16sQQ8I',raw,offset+72+80*i)
                    if section[0].rstrip(b'\0')==b'__n10bt':
                        pools.append(dict(segment=section[1].rstrip(b'\0').decode('ascii'),
                            address=section[2],bytes=section[3],alignment_log2=section[5],flags=section[8],
                            segment_start=va,segment_end=va+span,segment_protection=initial,segment_maximum_protection=maximum))
        if cmd == 5:
            if entry is not None or length != 288 or struct.unpack_from('<II', raw, offset + 8) != (6, 68):
                raise ValueError('unexpected ARM64 thread entry')
            entry = struct.unpack_from('<Q', raw, offset + 16 + 256)[0]
        offset += length
    symbols = {}
    for line in symbols_text.splitlines():
        parts = line.split()
        if len(parts) >= 3 and re.fullmatch('[0-9a-fA-F]+', parts[0]):
            symbols[parts[-1]] = int(parts[0], 16)
    required = ('__start', '_start_first_cpu', '_arm_init', '_arm_vm_init', '_pmap_bootstrap', '_PE_init_platform')
    if (offset != 32 + size or undefined.strip() or any(n not in symbols for n in required) or
        entry is None or symbols['__start'] != entry or
        not any(s['initial_protection'] & 4 and s['virtual_address'] <= entry < s['virtual_address'] + s['file_size'] for s in segments)):
        raise ValueError('current entry/undefined/layout output contract failed')
    result=dict(output_sha256=hashlib.sha256(raw).hexdigest(), output_bytes=len(raw),
                entry_virtual_address=hex(entry), architecture='arm64', mach_o_type='MH_EXECUTE',
                entry_symbols={n: hex(symbols[n]) for n in required}, segments=segments,
                undefined_symbols=[], deployment_ready=False)
    if leaf:
        if len(pools)!=1:raise ValueError('one actual Exynos zero-fill pool required')
        pool=pools[0];start=pool['address'];end=start+pool['bytes']
        selected=[s for s in segments if s['virtual_size']]
        base=min(s['virtual_address'] for s in selected);limit=max(s['virtual_address']+s['virtual_size'] for s in selected)
        mapper=symbols.get('_n10_exynos_bootstrap_map')
        span=(limit-base+16383)&~16383
        if (not 0<span<=33554432 or base%16384 or pool['segment']!='__DATA' or pool['bytes']!=pool_bytes or start%16384 or pool['alignment_log2']<14 or
            pool['flags']&255!=1 or pool['segment_protection']!=3 or
            pool['segment_maximum_protection']&pool['segment_protection'] != pool['segment_protection'] or
            not pool['segment_start']<=start<end<=pool['segment_end'] or
            symbols.get('_bootstrap_pagetables')!=start or not base<=start<end<=limit or mapper is None or
            not any(s['initial_protection']&4 and s['virtual_address']<=mapper<s['virtual_address']+s['file_size'] for s in segments)):
            raise ValueError('actual new mapper/BSS pool/source payload containment failed')
        result.update(PC_only=True,physical_ready=False,bootstrap_pool=pool,
            mapper_virtual_address=hex(mapper),memory_image_span_bytes=span,
            memory_image_virtual_base=hex(base),entry_offset=entry-base,
            bootstrap_pool_relative_offset=start-base,physical_reservation_verified=False)
    return result


def build(work, output, *, leaf=False, checked=False, storage=False, memdev=False, user_exception_fetch=False, readonly_ram_nub=False, owned_ram_factory=False, genuine_block_driver=False, mockfs_root=False, ios16_root=False):
    if type(ios16_root) is not bool or (ios16_root and mockfs_root):
        raise ValueError('v342 iOS 16 root overlay is its own opt-in on top of MOCKFS')
    if ios16_root:
        import prepare_ios16_root as ios16_scope
        mockfs_root = True
    if type(mockfs_root) is not bool or (mockfs_root and (storage or memdev or user_exception_fetch or
            readonly_ram_nub or owned_ram_factory or genuine_block_driver)):
        raise ValueError('MOCKFS memory-root overlay is a closed checked-lane opt-in only')
    if mockfs_root:
        import prepare_mockfs_root as mockfs_scope
        checked = True
    import phase1_owned_ram_kernel_integration as factory
    factory.mode(owned_ram_factory,storage,memdev,user_exception_fetch,readonly_ram_nub)
    import phase1_genuine_block_driver_native as driver
    driver.mode(genuine_block_driver,owned_ram_factory)
    # Reuse only provisioning/configuration primitives; never the v83 tests/build.
    if type(readonly_ram_nub) is not bool or (readonly_ram_nub and not storage):
        raise ValueError('explicit nub opt-in requires the storage lane')
    if readonly_ram_nub:
        import phase1_readonly_ram_block_device as ram
    if type(user_exception_fetch) is not bool:
        raise ValueError('explicit boolean user exception fetch opt-in required')
    if memdev and not storage:
        raise ValueError('memdev integration requires the storage final-link lane')
    if memdev:
        import phase1_memdev_kernel_integration as memdev_scope
    if user_exception_fetch:
        import prepare_user_exception_fetch as fetch_scope
        checked = True
    if storage:
        checked = True
    if checked:leaf=True
    ci = ci_context(leaf, checked, storage=True, owned_ram_factory=owned_ram_factory,genuine_block_driver=genuine_block_driver) if storage else ci_context(leaf, checked, mockfs_root=mockfs_root, ios16_root=ios16_root)
    if storage:
        import phase1_iostorage_kernel_link as storage_link
        storage_link.verify_sources(readonly_ram_nub)
    if leaf and os.environ.get('N10_BUILD_ONLY','false')!='false':
        raise ValueError('new leaf scope has no retained-PASS skip gate')
    prior_pass = None if leaf else prior_pass_authorization(ci)
    bootstrap.provision(work, output, ci=ci,leaf=leaf,checked=checked)
    provisioned = json.loads((work / 'context.json').read_text())
    source, tool = Path(provisioned['source']), Path(provisioned['tool'])
    private = PRIVATE / 'windows-xnu'
    if private.exists():
        raise ValueError('fresh current production roots required')
    private.mkdir()
    state = dict(kind='v84-current-native-selected-link', phase='building', passed=False,
                 ci_context=provisioned['ci_context'], public_source_commit=COMMIT,
                 synthetic_board_inputs=True, full_upstream_make_build=False,
                 deployment_ready=False, hardware_verified=False, device_operations=[])
    if leaf:state.update(kind='v93-exynos-leaf-bootstrap-pc',PC_only=True,physical_ready=False,whole_XNU_kernel_entry_executed=False,hardware_XNU_executed=False)
    if checked:state.update(kind='v94-exynos-checked-ptpage-pc')
    if mockfs_root:state.update(kind=mockfs_scope.KIND)
    if ios16_root:state.update(kind=ios16_scope.KIND)
    if storage:
        state.update(kind='phase1-iostorage-final-link-pc', storage={'stage': 'pending'})
    if memdev:
        state.update(kind='v170-memdev-kernel-link-pc', memdev=memdev_scope.begin())
    if user_exception_fetch:
        state['user_exception_fetch_link'] = fetch_scope.link_begin()
    if readonly_ram_nub:
        state['readonly_ram_nub'] = ram.begin()
        if owned_ram_factory:state['readonly_ram_nub']['owned_ram_factory_link'] = state['owned_ram_factory'] if 'owned_ram_factory' in state else dict(passed=False,compile_attempts=0)
    if owned_ram_factory:state['owned_ram_factory'] = state['readonly_ram_nub']['owned_ram_factory_link']
    state['build_only_prior_pass'] = prior_pass
    bootstrap.write_json(output / 'result.json', state)
    original_env = dict(os.environ)
    try:
        if memdev:
            extra_patch = memdev_scope.apply_patch(source, output, provisioned['sdk'], state['memdev'])
            state['memdev'].update(stage='configuration', failure_code='configuration_failed')
        if user_exception_fetch:
            fetch_patch = fetch_scope.apply(source, output)
            state['user_exception_fetch'] = fetch_patch
        if mockfs_root:
            mockfs_patch = mockfs_scope.apply(source, output)
            state['mockfs_root'] = mockfs_patch
        if ios16_root:
            ios16_patch = ios16_scope.apply(source, output)
            state['ios16_root'] = ios16_patch
        os.environ.update(N10_CC=provisioned['compiler'], N10_SDKROOT=provisioned['sdk'],
                          N10_MAKE=shutil.which('make') or 'make')
        makefiles, configured = {}, []
        for component in native.COMPONENTS:
            directory = private / 'configured/DEVELOPMENT' / component
            makefiles[component] = bootstrap.configure(source, tool, directory, component=component)
            configured.append(dict(variant='DEVELOPMENT', component=component,
                headers={p.name: native.file_sha(p) for p in directory.glob('*.h')},
                makefile_sha256=native.file_sha(directory / 'Makefile')))
        patched = {}
        for patch in provisioned['patch_sha256']:
            for line in (ROOT / 'note10/xnu26/patches' / patch).read_text().splitlines():
                if line.startswith('+++ b/'):
                    name = line[6:]
                    patched[name] = native.file_sha(source / name)
        if memdev:
            patched[extra_patch['source']] = extra_patch['postimage_sha256']
        if user_exception_fetch:
            patched[fetch_scope.REL] = fetch_patch['postimage_sha256']
            patched[fetch_scope.HEADER_REL] = fetch_patch['header_sha256']
        if mockfs_root:
            patched.update({row['source']: row['postimage_sha256'] for row in mockfs_patch['patches']})
        if ios16_root:
            patched.update(ios16_patch['postimage_sha256'])
        configuration = dict(source_directory=source.relative_to(ROOT).as_posix(),
            source_commit=COMMIT, configured=configured, patched_source_sha256=patched)
        if memdev:
            configuration['extra_memdev_patch'] = extra_patch
        if mockfs_root:
            configuration['mockfs_root_overlay'] = mockfs_patch
        if ios16_root:
            configuration['ios16_root_overlay'] = ios16_patch
        bootstrap.write_json(private / 'configure-result.json', configuration)
        target = json.loads((ROOT / 'note10/target.json').read_text())
        library = ROOT / target['research_directory'] / ('libdispatch-' + LIBDISPATCH)
        library.mkdir(parents=True, exist_ok=False)
        for n, command in enumerate((['git', 'init', '-q'],
            ['git', 'fetch', '--depth=1', 'https://github.com/apple-oss-distributions/libdispatch.git', LIBDISPATCH],
            ['git', 'checkout', '-q', '--detach', 'FETCH_HEAD'])):
            bootstrap.run(command, library, output / ('libdispatch-' + str(n) + '.log'))
        if subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=library).decode().strip() != LIBDISPATCH:
            raise ValueError('exact genuine public firehose source required')
        header = ROOT / 'host-tools/opensource-declarations/os/firehose_buffer_private.h'
        header.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(library / 'os/firehose_buffer_private.h', header)
        import cloud_compile
        import export_source_headers
        import generate_link_metadata
        import generate_native_mig
        import generate_native_extra
        import compile_native_components
        import generate_assym
        import compile_public_dependencies
        import compile_link_metadata
        from link_experimental_kernel import layout_flags
        if memdev:
            state['memdev'].update(stage='header-generation', failure_code='header_generation_failed')
        with (output / 'current-generation.log').open('w') as log, contextlib.redirect_stdout(log):
            cloud_compile.sdk_declarations()
            export_source_headers.main()
            generate_link_metadata.main()
            generate_native_mig.main()
            generate_native_extra.main()
        generated = generated_inputs(private)
        rows = native.inventory(makefiles, source, generated, private)
        if storage and len(rows) != 1067:
            raise ValueError('accepted checked native inventory count required')
        bootstrap.selected_sources(makefiles)
        resource = Path(subprocess.check_output([provisioned['compiler'], '-print-resource-dir']).decode().strip())
        runtime = resource / 'lib/darwin/libclang_rt.cc_kext_ios.a'
        arches = bootstrap.run(['xcrun', 'lipo', '-archs', runtime], ROOT, output / 'compiler-runtime-architecture.log').decode().split()
        if 'arm64' not in arches:
            raise ValueError('plain arm64 current compiler runtime required')
        toolchain = dict(compiler=provisioned['compiler'], sdk=provisioned['sdk'],
            compiler_version=subprocess.check_output([provisioned['compiler'], '--version']).decode(),
            runtime=dict(path=str(runtime), sha256=native.file_sha(runtime), architectures=arches))
        producer = dict(source_commit=provisioned['ci_context']['GITHUB_SHA'], ci_context=provisioned['ci_context'],
            source_root=str(source), objects_root=str(private / 'objects/DEVELOPMENT'),
            public_source_commit=COMMIT, public_libdispatch_commit=LIBDISPATCH,
            patch_sha256=provisioned['patch_sha256'], configuration='DEVELOPMENT_ARM64_EXYNOS9825',
            toolchain=toolchain, fresh_work_root=str(work))
        producer['recipe_sha256'] = {n: native.file_sha(ROOT / 'note10/xnu26' / n) for n in (
            'build_current_native_kernel.py', 'current_native_kernel.py', 'build_native_bootstrap_selection.py',
            'prepare_native_bootstrap_selection.py', 'compile_native_components.py', 'generate_native_mig.py',
            'generate_native_extra.py', 'generate_assym.py', 'generate_link_metadata.py',
            'compile_public_dependencies.py', 'compile_link_metadata.py', 'export_source_headers.py',
            'link_experimental_kernel.py', 'audit_link_inputs.py', 'cloud_compile.py')}
        if leaf:
            producer['recipe_sha256'].update({n:native.file_sha(ROOT/'note10/xnu26'/n) for n in
                ('prepare_exynos_leaf_mapper.py','exynos_leaf_mapper.S','exynos_leaf_mapper.h')})
        if checked:
            producer['candidate_kind']='v94-exynos-checked-ptpage-pc'
            producer['recipe_sha256'].update({n:native.file_sha(ROOT/'note10/xnu26'/n) for n in
                ('prepare_exynos_checked_ptpage.py','exynos_checked_ptpage.c')})
        if mockfs_root:
            producer['mockfs_root'] = mockfs_patch
            producer['recipe_sha256']['prepare_mockfs_root.py'] = native.file_sha(ROOT / 'note10/xnu26/prepare_mockfs_root.py')
        if ios16_root:
            producer['ios16_root'] = ios16_patch
            producer['recipe_sha256']['prepare_ios16_root.py'] = native.file_sha(ROOT / 'note10/xnu26/prepare_ios16_root.py')
        if memdev:
            producer['extra_memdev_patch'] = extra_patch
            producer['recipe_sha256'].update({n: native.file_sha(ROOT / 'note10/xnu26' / n) for n in
                ('phase1_memdev_kernel_integration.py', 'prepare_memdev_wide_extent.py',
                 'phase1_iostorage_declaration.py', 'phase1_iostorage_native_complete.py', 'user_instruction_diagnostics.py')})
        if user_exception_fetch:
            producer['user_exception_fetch'] = fetch_patch
            producer['recipe_sha256'].update({n: native.file_sha(ROOT / 'note10/xnu26' / n) for n in
                ('prepare_user_exception_fetch.py', 'user_instruction_header_context.h',
                 'note10_user_instruction_fetch.c', 'note10_user_instruction_fetch.h')})
        if readonly_ram_nub:
            producer['readonly_ram_nub'] = ram.profile()
            producer['recipe_sha256']['phase1_readonly_ram_block_device.py'] = native.file_sha(ROOT / 'note10/xnu26/phase1_readonly_ram_block_device.py')
        if owned_ram_factory:
            producer[factory.KEY] = factory.profile()
            producer['recipe_sha256'].update({n:native.file_sha(ROOT/'note10/xnu26'/n) for n in ('phase1_owned_ram_kernel_integration.py','phase1_owned_ram_factory_object.py','note10_owned_ram_nub.cpp','note10_owned_ram_nub.h')})
        if genuine_block_driver:
            producer[driver.KEY]=driver.profile();producer['recipe_sha256']['phase1_genuine_block_driver_native.py']=native.file_sha(ROOT/'note10/xnu26/phase1_genuine_block_driver_native.py')
        binding_files = ('configure-result.json', 'exports-result.json', 'native-mig-result.json',
                         'native-extra-result.json', 'native-link/generate-result.json')
        bindings = {n: native.file_sha(private / n) for n in binding_files}
        flags, layout = layout_flags((source / 'makedefs/MakeInc.def').read_text())
        bindings.update(KDK_public_input_sha256=cloud_compile.KDK_SHA,
                        public_firehose_header_sha256=native.file_sha(header),
                        link_flags_sha256=native.digest(flags))
        if memdev:
            bindings['extra_memdev_patch_binding'] = native.digest(extra_patch)
        if user_exception_fetch:
            bindings['user_exception_fetch'] = native.digest(fetch_patch)
        if mockfs_root:
            bindings['mockfs_root'] = native.digest(mockfs_patch)
        if ios16_root:
            bindings['ios16_root'] = native.digest(ios16_patch)
        if readonly_ram_nub:
            bindings['readonly_ram_nub'] = native.digest(ram.profile())
        if owned_ram_factory:bindings[factory.KEY] = native.digest(factory.profile())
        if genuine_block_driver:bindings[driver.KEY]=native.digest(driver.profile())
        dep_paths = {'@public/libdispatch/firehose_buffer.c': library / 'src/firehose/firehose_buffer.c',
            '@metadata/version.c': private / 'native-link/version.c',
            '@metadata/lastkerneldataconst.c': source / 'libsa/lastkerneldataconst.c',
            '@metadata/lastkernelconstructor.c': source / 'libsa/lastkernelconstructor.c'}
        if user_exception_fetch:
            dep_paths[fetch_scope.UNIT] = ROOT / fetch_scope.SOURCE
        if owned_ram_factory:dep_paths[factory.UNIT] = ROOT/factory.SOURCE
        current = dict(kind='v84-current-native', producer=producer, producer_id=native.digest(producer),
            bindings=bindings, input_binding=native.digest(bindings), inventory=rows,
            dependencies={n: dict(path=str(p), source_sha256=native.file_sha(p)) for n, p in dep_paths.items()})
        if memdev:
            state['memdev'].update(stage='inventory-binding', failure_code='inventory_binding_failed')
            memdev_scope.bind_inventory(current, state['memdev'])
            diagnostic_roots = memdev_scope.roots(source, output, provisioned['sdk'])
        bootstrap.write_json(output / 'producer-context.json', current)
        with (output / 'current-compilation.log').open('w') as log, contextlib.redirect_stdout(log):
            if memdev:
                state['memdev'].update(stage='native-c', failure_code='native_c_compile_failed')
            c = compile_native_components.main(current, 'C')
            base = next(r['command'] for r in c['units'] if r['source'] == 'osfmk/arm64/machine_routines.c')
            assym = generate_assym.main(current, base)
            current['assembly_input'] = native.digest(assym)
            if memdev:
                state['memdev'].update(stage='native-cxx', failure_code='native_cxx_compile_failed')
            cxx = compile_native_components.main(current, 'C++')
            if memdev:
                state['memdev'].update(stage='native-asm', failure_code='native_asm_compile_failed')
            assembly = compile_native_components.main(current, 'assembly')
            if memdev:
                state['memdev'].update(stage='firehose', failure_code='firehose_compile_failed')
            firehose = compile_public_dependencies.main(current,
                next(r['command'] for r in c['units'] if r['source'] == 'libkern/os/log.c'))
            if memdev:
                state['memdev'].update(stage='metadata', failure_code='metadata_compile_failed')
            metadata = compile_link_metadata.main(current, base)
            if user_exception_fetch:
                if memdev:
                    state['memdev'].update(stage='user-exception-fetch', failure_code='fetch_provider_compile_failed')
                fetch_report = fetch_scope.compile_provider(current, source, private)
        if memdev:
            state['memdev']['failure_code'] = 'compile_metadata_failed'
            memdev_scope.collect_compile_reports(private, state['memdev'], diagnostic_roots,
                                                 user_exception_fetch=user_exception_fetch)
        bootstrap.write_json(output / 'producer-context.json', current)
        objects = [r for report in (c, cxx, assembly, firehose, metadata) for r in report['units']]
        if user_exception_fetch:
            objects += fetch_report['units']
        bootstrap.write_json(output / 'current-object-receipts.json', objects)
        if storage:
            storage_options = {}
            if memdev:
                state['memdev'].update(stage='storage-compile', failure_code='storage_compile_failed')
                storage_options['diagnostic_sink'] = memdev_scope.storage_sink(state['memdev'], diagnostic_roots)
            storage_rows = storage_link.compile_storage(current, work, output, state['storage'], **storage_options)
            if owned_ram_factory:
                state['owned_ram_factory']['compile_attempts'] = 1
                factory_report = factory.compile_provider(current, source, private, output/'storage/public-sdk-objects/include')
                objects += factory_report['units']
                bootstrap.write_json(output/'current-object-receipts.json', objects)
            alias_options = dict(memdev_current=current, memdev_observation=state['memdev']) if memdev else {}
            if user_exception_fetch:
                alias_options.update(fetch_current=current, fetch_observation=state['user_exception_fetch_link'])
            if readonly_ram_nub:
                alias_options.update(nub_current=current, nub_observation=state['readonly_ram_nub'])
            aliases, alias_evidence = aliases_for_current(source, objects + storage_rows, output, **alias_options)
            state['storage']['stage'] = 'storage-final-link'
            link_options = dict(storage_rows=storage_rows)
            if memdev:
                state['memdev'].update(stage='final-link', failure_code='final_link_admission_failed')
                link_options['runner'] = memdev_scope.link_runner(state['memdev'], diagnostic_roots)
            linked = native.direct_link(current, objects, output, provisioned['compiler'], provisioned['sdk'],
                                        flags, aliases, toolchain['runtime'], **link_options)
        else:
            fetch_options = dict(fetch_current=current, fetch_observation=state['user_exception_fetch_link']) if user_exception_fetch else {}
            aliases, alias_evidence = aliases_for_current(source, objects, output, **fetch_options)
            linked = native.direct_link(current, objects, output, provisioned['compiler'], provisioned['sdk'],
                                        flags, aliases, toolchain['runtime'])
        state.update(link=linked, alias_evidence=alias_evidence, layout_variables=layout,
                     producer_id=current['producer_id'], input_binding=current['input_binding'])
        if not linked['link_succeeded']:
            raise RuntimeError('current direct kernel link failed')
        if memdev:
            state['memdev'].update(stage='kernel-intrinsics', failure_code='kernel_intrinsic_failed')
        kernel = output / 'current-native.macho'
        undefined = bootstrap.run(['xcrun', 'nm', '-u', kernel], ROOT, output / 'kernel-undefined.log').decode()
        symbols = bootstrap.run(['xcrun', 'nm', kernel], ROOT, output / 'kernel-symbols.log').decode()
        # v523: OVERLAY 0189 sets the Exynos bootstrap pool to 132 pages (2 GiB window; v454: 68, v382: 36); other scopes keep 10.
        state.update(intrinsic_kernel_result(kernel, symbols, undefined,leaf=leaf,pool_bytes=2162688 if ios16_root else 163840))
        if storage:
            if memdev:
                state['memdev'].update(stage='storage-final-symbols', failure_code='storage_final_symbols_failed')
            storage_link.verify_final_symbols(symbols, linked, state['storage'], current=current)
        if memdev:
            memdev_scope.final_symbols(symbols, linked, state['memdev'], current=current)
        if user_exception_fetch:
            fetch_scope.final_symbols(symbols, linked, current, state['user_exception_fetch_link'])
        if readonly_ram_nub:
            ram.final_symbols(symbols, linked, current, state['readonly_ram_nub'])
        if owned_ram_factory:factory.final_symbols(symbols,linked,current,state['owned_ram_factory'])
        state.update(phase='complete', passed=True, native_objects=len(rows), dependency_objects=len(current['dependencies']),
                     candidate_archive_used=False, old_suites_executed=0)
    except BaseException as error:
        if memdev:
            try:
                diagnostic_roots = memdev_scope.roots(source, output, provisioned['sdk'])
                memdev_scope.collect_compile_reports(private, state['memdev'], diagnostic_roots,
                                                     user_exception_fetch=user_exception_fetch)
                reports = state['memdev']['completed_compile_reports']
                expected = {'native-c': 'current-c-result.json', 'native-cxx': 'current-cxx-result.json',
                    'native-asm': 'current-asm-result.json', 'firehose': 'current-public-result.json',
                    'metadata': 'current-link-metadata-result.json',
                    'user-exception-fetch': 'current-user-exception-fetch-result.json'}.get(state['memdev']['stage'])
                if expected is not None and expected not in reports:
                    observation = state['memdev']
                    observation.update(compile_counts_complete=False,
                        recorded_native_compile_attempts=observation['native_compile_attempts'],
                        recorded_dependency_compile_attempts=observation['dependency_compile_attempts'])
                    if state['memdev']['stage'].startswith('native-'):
                        observation.update(native_compile_attempts=None, native_compiler_successes=None)
                    else:
                        observation.update(dependency_compile_attempts=None, dependency_compiler_successes=None)
                if isinstance(error, subprocess.TimeoutExpired) and state['memdev']['stage'] != 'final-link':
                    raw = error.stderr or b''
                    state['memdev']['timeout_diagnostics'] = memdev_scope.summarize(
                        raw.encode() if isinstance(raw, str) else raw, diagnostic_roots)
            except Exception as observation_error:
                state['memdev']['observation_error_type'] = type(observation_error).__name__
        state.update(phase='failed', passed=False, error=type(error).__name__ + ': ' + str(error))
        raise
    finally:
        if memdev:
            observation = state['memdev']
            observation['storage_compile_attempts'] = state['storage'].get('target_object_compile_attempts', 0)
            observation['storage_compiler_successes'] = sum(
                row.get('returncode') == 0 for row in observation.get('storage_diagnostics', []))
            observation['storage_objects'] = state['storage'].get('compiled_arm64_objects', 0)
            counts = [observation[k] for k in
                ('native_compile_attempts', 'dependency_compile_attempts', 'storage_compile_attempts')]
            if owned_ram_factory:
                state['owned_ram_factory']['compile_attempts']=int((private/'objects/DEVELOPMENT/FACTORY-COMPILE-STARTED.json').exists())
                counts.append(state['owned_ram_factory']['compile_attempts'])
            observation['total_target_compile_attempts'] = sum(counts) if all(type(n) is int for n in counts) else None
        if user_exception_fetch and storage and memdev:
            try:
                state['user_exception_tool_counts'] = fetch_scope.tool_counts(private, state['memdev'], state['passed'], owned_ram_factory=owned_ram_factory,genuine_block_driver=genuine_block_driver,family_IIG=state['storage'].get('driver_compile',{}).get('IIG'))
            except (OSError, ValueError, KeyError, TypeError) as error:
                state.update(phase='failed', passed=False, error='new tool count proof: ' + type(error).__name__)
        bootstrap.write_json(output / 'result.json', state)
        if not storage:
            collect_evidence(private, output)
        os.environ.clear()
        os.environ.update(original_env)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--work', required=True)
    p.add_argument('--output', required=True)
    p.add_argument('--exynos-leaf',action='store_true',help='closed v93 PC-only EXYNOS mapper source candidate')
    p.add_argument('--exynos-checked-pages',action='store_true',help='closed v94 PC-only checked allocator plus mapper')
    p.add_argument('--user-exception-fetch', action='store_true', help='opt-in checked USER64 caller plus genuine fetch provider')
    p.add_argument('--mockfs-root', action='store_true', help='opt-in MOCKFS memory root overlay')
    p.add_argument('--ios16-root', action='store_true', help='opt-in v342 iOS 16 root overlay (implies MOCKFS)')
    args = p.parse_args()
    work, output = bootstrap.private(args.work), bootstrap.private(args.output)
    if work == output or work.is_relative_to(output) or output.is_relative_to(work):
        p.error('disjoint fresh private roots required')
    try:
        build(work, output,leaf=args.exynos_leaf,checked=args.exynos_checked_pages,
              user_exception_fetch=args.user_exception_fetch, mockfs_root=args.mockfs_root,
              ios16_root=args.ios16_root)
    except BaseException:
        print('current native payload build failed; private evidence retained', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
