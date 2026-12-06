// SPDX-License-Identifier: GPL-3.0-or-later
// This GET and header are observed in Zoom's public profile-menu application
// N$7 wrapper; it reads the signed-in user's profile menu, not the admin API.
// Run in the provider page world at an exact compiled Zoom inspection URI.
async function readJson(response) {
    const reader = response.body.getReader();
    const chunks = [];
    let length = 0;
    while (true) {
        const {done, value} = await reader.read();
        if (done)
            break;
        length += value.byteLength;
        if (length > 1024 * 1024) {
            await reader.cancel();
            throw new Error('Profile response exceeds inspection bound');
        }
        chunks.push(value);
    }
    const bytes = new Uint8Array(length);
    let offset = 0;
    for (const chunk of chunks) {
        bytes.set(chunk, offset);
        offset += chunk.byteLength;
    }
    return JSON.parse(new TextDecoder().decode(bytes));
}
const readOptions = {
    method: 'GET', credentials: 'same-origin', redirect: 'error', cache: 'no-store',
    headers: {'X-Requested-With': 'xmlhttprequest'},
};
const response = await fetch('/profile/menu', readOptions);
const result = {httpStatus: response.status};
const type = response.headers.get('Content-Type') || '';
if (type.includes('application/json')) {
    const payload = await readJson(response);
    // Zoom's published wrapper resolves result only when errorCode === 0.
    // This is a protocol success flag, not proof of any particular identity.
    result.apiSuccess = payload.errorCode === 0;
    result.schema = globalThis.calendarInspectionSchema(payload);
} else {
    result.nonJsonResponse = true;
}
// Inspect presence only, never evaluate page scripts or copy literal values.
// Zoom's public shell reads its authenticated microsDatas.userId field. The
// report can show whether an account identifier is also present, without
// treating that structure alone as authorization evidence.
result.inlineIdentityFields = {};
const inlineScripts = [...document.querySelectorAll('script:not([src])')]
    .map(script => script.textContent || '');
const inline = inlineScripts.filter(text => text.length <= 256 * 1024 && text.includes('window.microsDatas'));
for (const key of ['userId', 'accountId', 'user_id', 'account_id']) {
    const literal = new RegExp('\\b' + key + '\\s*:\\s*["\u0027]');
    result.inlineIdentityFields[key] = inline.some(text => literal.test(text));
}
const profileData = globalThis.calendarInspectionData(inlineScripts);
result.profileDataJson = profileData !== null;
result.profileDataEncoding = {
    scriptPresent: inlineScripts.some(text => text.includes('window.__data__')),
    objectLiteral: inlineScripts.some(text => /window\.__data__\s*=\s*\{/.test(text)),
    jsonParse: inlineScripts.some(text => /window\.__data__\s*=\s*JSON\.parse\s*\(/.test(text)),
    assignmentAtStart: inlineScripts.some(text => /^\s*window\.__data__\s*=/.test(text)),
    bareDataReference: inlineScripts.some(text => /\b__data__\s*[.[]/.test(text)),
    assignCall: inlineScripts.some(text => /Object\.assign\s*\(\s*(?:window\.)?__data__/.test(text)),
};
result.profileDataParts = {};
for (const part of ['basic', 'profile', 'signIN']) {
    const member = '(?:window\\.)?__data__(?:\\.' + part + '|\\[["\u0027]' + part + '["\u0027]\\])';
    result.profileDataParts[part] = {
        referenced: inlineScripts.some(text => new RegExp(member).test(text)),
        objectLiteral: inlineScripts.some(text => new RegExp(member + '\\s*=\\s*\\{').test(text)),
        jsonParse: inlineScripts.some(text => new RegExp(member + '\\s*=\\s*JSON\\.parse').test(text)),
    };
}
if (profileData) {
    result.profileDataShape = globalThis.calendarInspectionSchema(profileData);
    result.selfProfile = typeof profileData.basic?.userId === 'string' &&
        profileData.basic.userId === profileData.basic.currUserId && profileData.basic.isAdminView === false;
}
if (window.__data__ && typeof window.__data__ === 'object') {
    result.runtimeProfileShape = globalThis.calendarInspectionSchema(window.__data__);
    const basic = window.__data__.basic;
    result.selfProfile = typeof basic?.userId === 'string' && basic.userId === basic.currUserId && basic.isAdminView === false;
}
// Public application bundle paths help identify the provider's normal user API.
// Reject arbitrary origins/non-bundle paths. All asset query values are
// discarded before reporting; they must never enter the diagnostic output.
const publicBundle = /^https:\/\/(?:[a-z]{2}[0-9]{2})?st[1-9]\.zoom\.us\/[A-Za-z0-9_./-]+\.m?js$/;
const scriptUrls = [...document.querySelectorAll('script[src]')].map(script => script.src);
for (const text of inlineScripts.filter(text => text.length <= 256 * 1024)) {
    const normalized = text.replace(/\\\//g, '/');
    scriptUrls.push(...[...normalized.matchAll(/https:\/\/(?:[a-z]{2}[0-9]{2})?st[1-9]\.zoom\.us\/[A-Za-z0-9_./-]+\.m?js/g)].map(match => match[0]));
}
if (typeof performance !== 'undefined')
    scriptUrls.push(...performance.getEntriesByType('resource').map(entry => entry.name));
// Inspection only: collect public static bundle paths from readable frames.
// No frame identity/result authorizes native operations. Cross-origin frames
// remain unreadable under the browser's ordinary same-origin policy.
for (const frame of [...document.querySelectorAll('iframe')].slice(0, 8)) {
    try {
        if (frame.contentDocument) {
            scriptUrls.push(...[...frame.contentDocument.querySelectorAll('script[src]')].map(script => script.src));
            scriptUrls.push(...frame.contentWindow.performance.getEntriesByType('resource').slice(0, 500).map(entry => entry.name));
        }
    } catch (_) {
        // External sign-in/captcha frames are deliberately outside inspection.
    }
}
result.publicScripts = [...new Set(scriptUrls
    .filter(src => typeof src === 'string' && src.length < 400 && !src.includes('#'))
    .map(src => src.split('?')[0])
    .filter(src => publicBundle.test(src)))]
    .slice(0, 40);
result.scriptDiagnostics = {
    count: scriptUrls.length,
    legacyStatic: scriptUrls.filter(src => typeof src === 'string' && src.includes('/static/')).length,
    legacyJavascript: scriptUrls.filter(src => typeof src === 'string' && src.includes('/static/') && /\.js(?:[?#]|$)/.test(src)).length,
    legacyRelative: scriptUrls.filter(src => typeof src === 'string' && src.startsWith('/') && src.includes('/static/')).length,
    inlineScripts: inlineScripts.length,
    inlineSaveContract: inlineScripts.some(text => text.includes('/rest/meeting/save')),
    cacheQueries: scriptUrls.filter(src => typeof src === 'string' && src.includes('?')).length,
    otherZoomCdn: scriptUrls.filter(src => typeof src === 'string' && /^https:\/\/st[3-9]\.zoom\.us\//.test(src)).length,
    frames: document.querySelectorAll('iframe').length,
    schedulerReady: typeof document.querySelector === 'function' && !!document.querySelector('input#topic'),
};
// Public scheduler routes only: never export arbitrary frame URLs, tenant
// domains, query strings, fragments, or paths containing meeting/user IDs.
const providerFrame = /^(https:\/\/(?:(?:[a-z]{2}[0-9]{2})?web\.)?zoom\.us)(\/(?:fe\/meeting(?:\/schedule)?|meeting\/schedule))\/?(?:[?#]|$)/;
result.providerFrames = [...document.querySelectorAll('iframe')].slice(0, 8)
    .map(frame => typeof frame.src === 'string' ? frame.src.match(providerFrame) : null)
    .filter(match => match !== null)
    .map(match => match[1] + match[2]);
// Normal draft defaults, observed in the public scheduler's Zi GET wrapper.
// No meeting number, delegated user, Save button or POST is involved.
if (window.setData?.model === 'meeting' && window.dataModel?.source !== 'user' && result.scriptDiagnostics.schedulerReady) {
    result.runtimeScheduleShape = globalThis.calendarInspectionSchema(window.dataModel);
    const draft = await fetch('/rest/meeting/schedule', readOptions);
    result.scheduleStatus = draft.status;
    if ((draft.headers.get('Content-Type') || '').includes('application/json')) {
        const payload = await readJson(draft);
        result.scheduleShape = globalThis.calendarInspectionSchema(payload);
        result.draftSyncFields = Object.entries(payload.result?.meeting || {})
            .filter(([name]) => /^[A-Za-z][A-Za-z0-9_]{1,100}$/.test(name) && /calendar|sync|push/i.test(name))
            .slice(0, 30).map(([name, field]) => ({field: name, shape: globalThis.calendarInspectionSchema(field)}));
    }
}
// Observed in Zoom's public getUserFeatureData wrapper. Never use an account,
// group, delegated-user or write endpoint. Export technical sync feature IDs
// and structural types only, never their configured values or other content.
if (window.dataModel?.featureLevel === 'user' && window.dataModel.isAdminView === false) {
    function hasBidirectionalCaption(value, depth = 0) {
        if (typeof value === 'string')
            return /bi-?directional sync/i.test(value);
        if (!value || typeof value !== 'object' || depth >= 4)
            return false;
        return Object.values(value).slice(0, 100).some(child => hasBidirectionalCaption(child, depth + 1));
    }
    const calendarResponse = await fetch('/profile/setting_json?tab=zoomMailCalendar', readOptions);
    result.calendarSettingsStatus = calendarResponse.status;
    result.syncFeatures = [];
    if ((calendarResponse.headers.get('Content-Type') || '').includes('application/json')) {
        const payload = await readJson(calendarResponse);
        const data = payload.result || payload;
        result.calendarSettingsShape = globalThis.calendarInspectionSchema(data);
        if (typeof data.featureOptions === 'string' && data.featureOptions.length <= 1024 * 1024) {
            const categories = JSON.parse(data.featureOptions);
            if (Array.isArray(categories)) {
                for (const category of categories.slice(0, 100)) {
                    if (!Array.isArray(category.options))
                        continue;
                    for (const feature of category.options.slice(0, 200)) {
                        const id = feature?.featureId;
                        if (typeof id === 'string' && /^[A-Za-z][A-Za-z0-9_.]{1,100}$/.test(id) && /sync/i.test(id) && result.syncFeatures.length < 30)
                            result.syncFeatures.push({featureId: id, shape: globalThis.calendarInspectionSchema(feature),
                                bidirectionalCaption: hasBidirectionalCaption(feature)});
                    }
                }
            }
        }
    }
}
return JSON.stringify(result);
