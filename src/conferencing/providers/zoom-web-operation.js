// SPDX-License-Identifier: GPL-3.0-or-later
// args and protocol are compiled native inputs, JSON-encoded by the provider.
// Reuse exactly the already-loaded first-party scheduler module (including its
// cache query), rather than re-executing the application under a different URL.
const deadline = Date.now() + 15000;
while (!document.querySelector('input#topic') && Date.now() < deadline)
    await new Promise(resolve => setTimeout(resolve, 250));
// Each refusal names its check with a fixed detail the provider allowlists
// (#59); nothing from the page goes into it.
if (window.setData?.model !== 'meeting')
    return JSON.stringify({error: 'unsupported', detail: 'scheduler_page'});
if (args.action === 'inspect')
    return JSON.stringify(await protocol.inspect(window.dataModel, args.expected, args.resource));
// #71: a Zoom deploy renames the module, so find it on the page by its place
// (missing, duplicate or classic when it is not loaded exactly once as a
// module), then its request wrapper by reviewed source (provider_client). An
// unreviewed module is refused here, before any request.
const found = protocol.schedulerScript(document.querySelectorAll('script[src]'), args.module);
if (found.error)
    return JSON.stringify(found);
let namespace;
try {
    namespace = await import(found.src);
} catch (_) {
    return JSON.stringify({error: 'unsupported', detail: 'scheduler_import'});
}
const client = await protocol.schedulerClient(namespace, args.module);
if (client.error)
    return JSON.stringify(client);
if (args.action === 'create')
    return JSON.stringify(await protocol.create(window.dataModel, args.expected, args.request, client));
if (args.action === 'update')
    return JSON.stringify(await protocol.update(window.dataModel, args.expected, args.request, args.resource, client));
if (args.action === 'remove')
    return JSON.stringify(await protocol.remove(window.dataModel, args.expected, args.resource, client));
return JSON.stringify({error: 'unsupported'});
