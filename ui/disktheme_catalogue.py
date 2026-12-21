# SPDX-License-Identifier: GPL-3.0-or-later
"""Emit the C v1 catalogue from tools/theme/catalogue_v1.json to stdout."""
import json
from pathlib import Path


def quoted(s):
    return json.dumps(s, ensure_ascii=True)


class Tables:
    def __init__(self):
        self.out = []
        self.names = {}

    def intern(self, ctype, init, array=False):
        key = ctype, init, array
        if key not in self.names:
            name = 'cat_%d' % len(self.names)
            self.names[key] = name
            self.add(ctype, name, init, array)
        return self.names[key]

    def add(self, ctype, name, init, array=False):
        self.out.append('static const %s %s%s = %s;' % (ctype, name, '[]' if array else '', init))

    def array(self, ctype, values):
        return self.intern(ctype, '{' + ', '.join(values) + '}', True)

    def strings(self, values):
        return self.array('char *const', [quoted(v) for v in values] + ['NULL'])

    def literal(self, value, key=None):
        fields = ['.key = ' + quoted(key)] if key is not None else []
        if isinstance(value, (dict, list)):
            fields.append('.kind = ' + ('DT_OBJECT' if isinstance(value, dict) else 'DT_ARRAY'))
            if value:
                items = [self.literal(v, k) for k, v in value.items()] if isinstance(value, dict) else [
                    self.literal(v) for v in value]
                fields += ['.count = %d' % len(items), '.child = ' + self.array('datum_t', items)]
        elif isinstance(value, str):
            fields += ['.kind = DT_STRING', '.text = ' + quoted(value)]
        elif value is None:
            fields += ['.kind = DT_NULL']
        else:
            fields += ['.kind = ' + ('DT_BOOLEAN' if isinstance(value, bool) else 'DT_INTEGER'),
                       '.number = %d' % value]
        return '{' + ', '.join(fields) + '}'

    def fields(self, fields):
        if not fields:
            return 'NULL'
        return self.array('field_t', ['{%s, &%s}' % (quoted(k), self.spec(s)) for k, s in fields.items()] +
                          ['{NULL, NULL}'])

    def spec(self, spec):
        t = spec['t']
        flags = []
        for key in ('req', 'accent', 'variant_pair', 'nullable'):
            if spec.get(key):
                flags.append('F_' + key.upper())
        if spec.get('cls') == 'any':
            flags.append('F_CLOCK')
        if spec.get('check') == 'increasing_gap16':
            flags.append('F_GAP16')
        args = ['.type = S_' + t.upper()]
        if flags:
            args += ['.flags = ' + ' | '.join(flags)]
        for k in ('min', 'max'):
            if t in ('int', 'radius'):
                args += ['.%s = %d' % (k, spec.get(k, -32768 if k == 'min' else 32767))]
        if t == 'ints':
            args += ['.bounds = ' + self.array('bounds_t', [
                '{%d, %d}' % (lo, hi) for lo, hi in zip(spec['min'], spec['max'])]),
                     '.n = %d' % len(spec['min'])]
        if t == 'list':
            args += ['.n = %d' % spec['n']]
        if t == 'glyph':
            args += ['.n = %d' % spec.get('max', 4)]
        if 'glyph_max' in spec:
            args += ['.n = %d' % spec['glyph_max']]
        if 'kind' in spec:
            args += ['.entry_kind = ' + quoted(spec['kind'])]
        for k in ('v', 'only', 'lits', 'icons'):
            if k in spec:
                args += ['.%s = %s' % (k, self.strings(spec[k]))]
        if 'item' in spec:
            args += ['.item = &' + self.spec(spec['item'])]
        if 'keys' in spec:
            args += ['.fields = ' + self.fields(spec['keys'])]
        if 'd' in spec:
            args += ['.def = &' + self.intern('datum_t', self.literal(spec['d']))]
        if 'd_from' in spec:
            args += ['.from = ' + quoted(spec['d_from'])]
        return self.intern('spec_t', '{' + ', '.join(args) + '}')


def generate(c):
    t = Tables()
    entries = []
    groups = {**c['groups'], **c['param_groups']}
    for entry, e in c['entries'].items():
        params = {}
        for g in e.get('inherit', ()):
            params.update(groups[g])
        params.update(e.get('params', {}))
        params = {k: v for k, v in params.items() if not k.startswith('_')}
        need = quoted(e['requires_header']) if 'requires_header' in e else 'NULL'
        entries.append('{%s, %s, %s, %s}' % (quoted(entry), quoted(e['kind']), t.fields(params), need))
    t.add('entry_t', 'entries', '{\n    ' + ',\n    '.join(entries) + '\n}', True)
    top = c['top']
    top['description']['d'] = ''
    for name, role in c['alias_defaults'].items():
        for var in ('dark', 'light'):
            top['aliases']['keys'][name]['keys'][var]['d'] = role
    root = t.fields(top)
    t.add('field_t *const', 'top_fields', root)
    for k in ('roles', 'font_roles', 'text_font_roles', 'icons', 'spdx'):
        t.add('char *const *const', k, t.strings(c[k]))
    for k, values in (
        ('base_faces', [c['base_faces'][k] for k in c['font_roles']]),
        ('faces', ['{%s, %s, %s, %s}' % (quoted(k), quoted(v[0]), int(v[1] == 'clock'), int(v[2] == 'ascii'))
                   for k, v in c['faces'].items()]),
    ):
        t.add('char *const' if k == 'base_faces' else 'face_t', k,
              '{\n    ' + ',\n    '.join(map(quoted, values) if k == 'base_faces' else values) + '\n}', True)
    rule_rows = []
    for fg, bg, under, alpha, need in c['contrast_rules']:
        rule_rows.append('{%d, %d, %d, %d, %d}' % (c['roles'].index(fg), c['roles'].index(bg),
                         c['roles'].index(under) if under else -1, alpha, need))
    t.add('contrast_t', 'contrast_rules', '{\n    ' + ',\n    '.join(rule_rows) + '\n}', True)
    receiver = c['receiver_base_colours']
    t.add('uint32_t', 'receiver_base[][69]', '{\n    ' + ',\n    '.join(
        '{' + ', '.join('0x' + receiver[v].get(k, '000000') for k in c['roles']) + '}'
        for v in ('dark', 'light')) + '\n}')
    targets = ['{%s, %s, %d, %d, %d}' % (quoted(k), quoted(a), w or 0, h or 0, reach)
               for k, values in c['targets'].items() if not k.startswith('_')
               for a, w, h, reach in values]
    t.add('target_t', 'targets', '{\n    ' + ',\n    '.join(targets) + '\n}', True)
    return '/* Generated by disktheme_catalogue.py from catalogue_v1.json. */\n' + '\n'.join(t.out) + '\n'


if __name__ == '__main__':
    root = Path(__file__).resolve().parents[2]
    print(generate(json.loads((root / 'tools/theme/catalogue_v1.json').read_text(encoding='ascii'))), end='')
