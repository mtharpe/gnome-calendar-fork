// SPDX-License-Identifier: GPL-3.0-or-later
// Developer-only (#71): the fingerprint Calendar computes for each function a
// Zoom scheduler bundle exports, marking those already reviewed. It reads the
// bundle as text and never runs it.
// Usage: gjs -m tools/zoom-scheduler-fingerprints.js app.<hash>.js
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';
import System from 'system';

const decode = file => new TextDecoder().decode(file.load_contents(null)[1]);
const root = Gio.File.new_for_uri(import.meta.url).get_parent().get_parent();
const protocol = new Function(`return (\n${decode(root.resolve_relative_path('src/conferencing/providers/zoom-web-protocol.js'))}\n);`)();
const header = decode(root.resolve_relative_path('src/conferencing/providers/gcal-conference-zoom-web.h'));
const reviewed = (/#define\s+GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS\s+"([^"]*)"/.exec(header)?.[1] ?? '').split(',');
if (System.programArgs.length !== 1) {
    printerr('Usage: gjs -m tools/zoom-scheduler-fingerprints.js <bundle.js>');
    System.exit(2);
}
const bundle = decode(Gio.File.new_for_commandline_arg(System.programArgs[0]));

// The source text Function.prototype.toString gives for a function
// declaration: from "function" to the brace that closes its body. Strings
// and template literals are single tokens; a regular expression literal with
// a bracket can end the slice early, and then the fingerprint just won't match.
const TOKEN = /`(?:\\[\s\S]|[^`\\])*`|"(?:\\[\s\S]|[^"\\])*"|'(?:\\[\s\S]|[^'\\])*'|[A-Za-z_$][\w$]*|\d[\w.]*|\S/g;
function functionSource(local) {
    const escaped = local.replace(/\$/g, '\\$');
    const starts = [...bundle.matchAll(new RegExp(`(?<![\\w$.])function\\s*${escaped}\\s*\\(`, 'g'))];
    if (starts.length !== 1)
        return null;
    let parens = 0, braces = 0, body = false;
    TOKEN.lastIndex = starts[0].index;
    for (let match; (match = TOKEN.exec(bundle));) {
        const token = match[0];
        if (!body) {
            parens += token === '(' ? 1 : token === ')' ? -1 : 0;
            body = parens === 0 && token === '{';
            braces = body ? 1 : 0;
        } else if (token === '{') {
            braces++;
        } else if (token === '}' && --braces === 0) {
            return bundle.slice(starts[0].index, TOKEN.lastIndex);
        }
    }
    return null;
}

const clause = [...bundle.matchAll(/export\s*\{([^}]*)\}/g)].pop()?.[1] ?? '';
for (const part of clause.split(',')) {
    const [local, name = local] = part.trim().split(/\s+as\s+/);
    const text = local ? functionSource(local) : null;
    if (!text)
        continue;
    const value = GLib.compute_checksum_for_string(GLib.ChecksumType.SHA256, protocol.normalizeSource(text), -1);
    print(`${name}\t${local}\t${value}${reviewed.includes(value) ? '\treviewed' : ''}`);
}
