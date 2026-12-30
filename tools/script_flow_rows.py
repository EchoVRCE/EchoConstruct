"""Reads recon/script_flow/graphs/<asset>.json into the canonical rows that echo::script::flow_header_rows,
flow_node_rows and flow_table_rows emit, one "<asset>\t<row>" line each.

    python tools/script_flow_rows.py <graphs dir> <out file> <asset>...
"""
import json
import os
import sys

ENTRY_RESIDUE = ('ENTRY_SHAPE: init_autorun', 'ENTRY_SHAPE: init_run_initialize_threads')


def text(value):
    if isinstance(value, bool):
        return 'true' if value else 'false'
    if value is None:
        return 'null'
    if isinstance(value, (str, int, float)):
        return str(value)
    return json.dumps(value, separators=(',', ':'), sort_keys=True)


def hexed(value):
    return '0x%x' % int(value, 16)


def residue_class(residue):
    """echo::script::table_residue_class: a residue without the decompiler text it quotes."""
    head = 'LISTENER_SHAPE: '
    if not residue.startswith(head):
        return residue
    if residue.startswith(head + 'filter'):
        return head + 'filter'
    rest = residue[len(head):]
    if rest == 'gated listener with a filter' or (
            rest.startswith('counter ') and rest.endswith((' not armed as tested', ' has no thread start'))):
        return residue
    return head + 'start'


def table_rows(asset, facts):
    rows = []
    for l in facts.get('listeners', []):
        fields = ''.join('\t%s=%s' % (k, l[k] if k in ('actor_var', 'counter', 'gate') else hexed(l[k]))
                         for k in sorted(l) if k != 'node' and l[k] is not None)
        rows.append('listener\t%s%s' % (hexed(l['node']), fields))
    for fn in facts.get('functions', []):
        params = [{'kind': p['kind'], 'name': hexed(p['name']), 'offset': p['offset']} for p in fn['params']]
        rows.append('function\t%s\taccepted=%s\tdisplay=%s\tlimit=%d\tparamnames=%s\tparams=%s\tparamtypes=%s\tstart=%s' % (
            hexed(fn['name']), text([hexed(x) for x in fn['accepted']]), fn['display'], fn['limit'],
            text([hexed(x) for x in fn['paramnames']]), text(params), text([hexed(x) for x in fn['paramtypes']]),
            hexed(fn['start'])))
    for residue in facts['graph_residue']:
        if residue not in ENTRY_RESIDUE:
            rows.append('table_residue\t' + residue_class(residue))
    return ['%s\t%s\n' % (asset, r) for r in rows]


def main():
    graphs, out = sys.argv[1], sys.argv[2]
    with open(out, 'w', encoding='utf-8', newline='\n') as f:
        for asset in sys.argv[3:]:
            with open(os.path.join(graphs, asset + '.json'), encoding='utf-8') as g:
                facts = json.load(g)
            for key in ('thread_count', 'thread_data_count'):
                value = facts[key]
                f.write('%s\t%s\t%s\n' % (asset, key, 'null' if value is None else value))
            for key in ('autorun', 'initialize', 'run'):
                for i, node in enumerate(facts.get(key, [])):
                    f.write('%s\t%s\t%d\t%s\n' % (asset, key, i, node))
            for residue in facts['graph_residue']:
                if residue in ENTRY_RESIDUE:
                    f.write('%s\tresidue\t%s\n' % (asset, residue))
            for name in sorted(facts['nodes']):
                node = facts['nodes'][name]
                fields = ''.join('\t%s=%s' % (key, text(node[key])) for key in sorted(node) if key != 'kind')
                f.write('%s\tnode\t%s\t%s%s\n' % (asset, name, node['kind'], fields))
            f.writelines(table_rows(asset, facts))


if __name__ == '__main__':
    main()
