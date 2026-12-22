#!/usr/bin/env python3
"""Build the web flasher site served from the 'ota' branch.

    build_site.py UPSTREAM_FLASHER SITE RELEASES

UPSTREAM_FLASHER is a checkout of meshcore-dev/flasher.meshcore.io (MIT), SITE is the ota
branch (observer files at its root) and RELEASES holds the main branch release assets.
The upstream flasher is copied into SITE, adjusted to run under a sub-path, and
SITE/config.json is written from the firmware files found.
"""
import json
import re
import shutil
import sys
from pathlib import Path

FILE = re.compile(r'^(?P<env>.+?)-(?P<version>v\d[^-]*)-[0-9a-f]{7,9}(?P<merged>-merged)?\.(?P<ext>bin|uf2|zip|hex)$')
ROLE = re.compile(r'^(?P<board>.+?)_(?P<role>repeater|room_server)(?P<rest>(_.*)?)$', re.I)
# these boards use a different flash layout in the observer build than in the standard one
NEW_LAYOUT = {'meshadventurer sx1262', 'meshadventurer sx1268', 'thinknode m2', 'thinknode m5',
              'nibble screen connect', 'nibble zero connect'}


def edit(path, old, new):
    text = path.read_text()
    if old not in text:
        sys.exit(f'{path}: upstream flasher changed, "{old}" not found')
    path.write_text(text.replace(old, new))


def copy_flasher(src, site):
    for name in ('css', 'img', 'js', 'lib'):
        shutil.rmtree(site / name, ignore_errors=True)
        shutil.copytree(src / name, site / name)
    for name in ('index.html', 'flasher.js', 'LICENSE'):
        shutil.copy(src / name, site / name)

    # relative paths: the site lives under /<repo>/
    for name in ('css/beer.css', 'css/flasher.css', 'flasher.js'):
        edit(site / 'index.html', f'="/{name}"', f'="./{name}"')
    for name in ('lib/beer.min.js', 'lib/vue.min.js', 'lib/overflow.vue.js', 'js/app.js', 'js/catalog.js'):
        edit(site / 'flasher.js', f'"/{name}"' if f'"/{name}"' in (site / 'flasher.js').read_text() else f"'/{name}'", f"'./{name}'")
    for js in (site / 'js').glob('*.js'):
        js.write_text(js.read_text().replace("'/lib/", "'../lib/"))
    edit(site / 'js/catalog.js', 'fetchJson(`/${configName}.json`)', 'fetchJson(`./${configName}.json`)')
    edit(site / 'index.html', ':src="`/img/', ':src="`img/')

    # GitHub Pages has no catch-all route, so keep the selection in the #fragment
    app = site / 'js/app.js'
    edit(app, "history[replace ? 'replaceState' : 'pushState'](null, '', path + location.search)",
         "history[replace ? 'replaceState' : 'pushState'](null, '', location.pathname + location.search + '#' + path)")
    edit(app, 'if(location.pathname === path) return;', 'if(hashPath() === path) return;')
    edit(app, 'isSamePage(location.pathname, path)', 'isSamePage(hashPath(), path)')
    edit(app, 'parsePath(config, location.pathname)', 'parsePath(config, hashPath())')
    edit(app, 'export function createSetup', "const hashPath = () => location.hash.slice(1) || '/';\n\nexport function createSetup")

    # an app-only flash goes to the first slot, so make sure that slot boots after an OTA update
    edit(site / 'js/flash.js', 'fileArray: [{ data: await blobToBinaryString(data), address }],',
         "fileArray: [{ data: await blobToBinaryString(data), address },\n"
         "      ...(address === ESP32_APP_ADDRESS ? [{ data: '\\xff'.repeat(0x2000), address: 0xe000 }] : [])],")

    catalog = site / 'js/catalog.js'
    edit(catalog, 'export const firmwareClasses = {', '''export const firmwareClasses = {
  timesync: {
    title: 'MeshCore + timesync',
    tooltip: 'Official MeshCore with timesync',
  },
  observer: {
    title: 'Observer + timesync',
    tooltip: 'MQTT observer firmware with timesync. Needs WiFi',
  },''')

    index = site / 'index.html'
    edit(index, '<title>MeshCore flasher</title>', '<title>MeshCore timesync flasher (unofficial)</title>')
    edit(index, '<span>flasher</span>', '<span>timesync flasher (unofficial)</span>')
    custom = '<button class="transparent" title="Custom Firmware">'
    edit(index, custom, '''<a class="button transparent" title="Docs" target="_blank" rel="noopener"
               href="https://github.com/drmessano/MeshCore/blob/main/docs/index.md">
              <i>menu_book</i>
              <span>Docs</span>
            </a>
            ''' + custom)
    # no flash-eraser files are hosted here
    edit(index, '<button @click="nrfErase"', '<button v-if="selected.device.erase" @click="nrfErase"')


def parse(files, prefix):
    for path in sorted(files):
        m = FILE.match(path.name)
        role = m and ROLE.match(m['env'])
        if role:
            yield role, m, prefix + path.name


def catalog(site, releases):
    observer = list(parse(site.glob('*-v*'), ''))
    standard = list(parse(releases.glob('*'), 'firmware/'))
    boards = {}
    for cls, found in (('timesync', standard), ('observer', observer)):
        for role, m, url in found:
            name = role['board'].replace('_', ' ')
            board = boards.setdefault(name.lower(), {'name': name, 'files': {}})
            variant = role['rest'].replace('_observer_mqtt', '').strip('_').replace('_', ' ')
            key = (cls, role['role'].lower(), variant)
            board['files'].setdefault(key, {}).setdefault(m['version'], []).append((m, url))

    devices = []
    for slug, board in sorted(boards.items()):
        all_files = [m for versions in board['files'].values() for files in versions.values() for m, _ in files]
        kind = ('esp32' if any(m['merged'] for m in all_files)
                else 'nrf52' if any(m['ext'] == 'zip' for m in all_files) else 'noflash')
        firmware = []
        for (cls, role, variant), versions in sorted(board['files'].items(), key=str):
            entry = {'class': cls, 'role': 'roomServer' if role == 'room_server' else 'repeater', 'version': {}}
            if variant:
                entry['subTitle'] = f'({variant})'
            if cls == 'observer' and slug in NEW_LAYOUT:
                entry['notice'] = '<p>First install on this board: tick <b>Erase device</b>.</p>'
            for version, files in sorted(versions.items(), reverse=True):
                listed = []
                for m, url in files:
                    if kind == 'esp32' and m['ext'] == 'bin':
                        type_ = 'flash-wipe' if m['merged'] else 'flash-update'
                    elif kind == 'nrf52' and m['ext'] == 'zip':
                        type_ = 'flash-update'
                    else:
                        type_ = 'download'
                    listed.append({'type': type_, 'name': url, 'title': url.split('/')[-1]})
                entry['version'][version] = {'files': listed}
            firmware.append(entry)
        devices.append({'name': board['name'], 'type': kind, 'firmware': firmware})

    return {
        'staticPath': '.',
        'role': {
            'repeater': {'icon': 'cell_tower', 'title': 'Repeater'},
            'roomServer': {'icon': 'forum', 'title': 'Room Server'},
        },
        'notice': {},
        'maker': {},
        'device': devices,
    }


def main():
    src, site, releases = map(Path, sys.argv[1:4])
    copy_flasher(src, site)
    shutil.rmtree(site / 'firmware', ignore_errors=True)
    (site / 'firmware').mkdir()
    for path in releases.glob('*'):
        if FILE.match(path.name):
            shutil.copy(path, site / 'firmware' / path.name)
    config = catalog(site, releases)
    (site / 'config.json').write_text(json.dumps(config, indent=1))
    (site / '.nojekyll').touch()
    count = lambda cls: sum(any(f['class'] == cls for f in d['firmware']) for d in config['device'])
    print(f"{len(config['device'])} boards: {count('timesync')} standard, {count('observer')} observer")


if __name__ == '__main__':
    main()
