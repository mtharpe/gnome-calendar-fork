// SPDX-License-Identifier: GPL-3.0-or-later
import '../tools/conference-session-schema.js';
import Gio from 'gi://Gio';

function assert(condition, message) {
    if (!condition)
        throw new Error(message);
}

const report = globalThis.calendarInspectionSchema({
    status: true,
    result: {
        userInfo: {
            userId: 'NeverLogThisUserId',
            accountId: 'NeverLogThisOrganization',
            displayEmail: 'private@example.org',
            displayName: 'NeverLogThisName',
            access_token: 'NeverLogThisToken',
        },
        'NeverLogThisDynamicKey': 'NeverLogThisValue',
    },
});
const text = JSON.stringify(report);
assert(!text.includes('NeverLogThis'), 'Profile values or dynamic keys escaped redaction');
assert(!text.includes('private@example.org'), 'Email escaped redaction');
assert(report.fields.status.type === 'boolean', 'Boolean type was not preserved');
const identity = report.fields.result.fields.userInfo;
assert(identity.fields.userId.type === 'string', 'User ID field structure was lost');
assert(identity.fields.accountId.type === 'string', 'Organization field structure was lost');
assert(identity.omittedKeys === 1, 'Unknown credential field was not omitted');
assert(report.fields.result.omittedKeys === 1, 'Dynamic field names were not omitted');

const sequence = globalThis.calendarInspectionSchema([
    {id: 'NeverLogThisFirst'},
    {id: 'NeverLogThisSecond'},
]);
assert(sequence.type === 'array' && sequence.length === 2, 'Array shape was lost');
assert(sequence.sample.fields.id.type === 'string', 'Array sample shape was lost');
assert(!JSON.stringify(sequence).includes('NeverLogThis'), 'Array values escaped redaction');

const cycle = {result: {}};
cycle.result.userInfo = cycle;
assert(JSON.stringify(globalThis.calendarInspectionSchema(cycle)).length < 4096,
    'Recursive structure was not bounded');
assert(globalThis.calendarInspectionSchema(null).type === 'null', 'Null was not handled');
const embedded = globalThis.calendarInspectionData([
    'window.__data__ = {"basic":{"userId":"NeverLogThisUser","currUserId":"NeverLogThisUser","accountId":"NeverLogThisAccount"},"profile":{"displayName":"braces } and { in text"}};',
]);
assert(embedded.basic.userId === 'NeverLogThisUser', 'Literal provider data was not parsed');
assert(globalThis.calendarInspectionData(['window.__data__ = (() => {throw new Error("must not execute");})();']) === null,
    'Executable page data was accepted');
assert(globalThis.calendarInspectionData(['window.__data__ = {"basic": {']) === null,
    'Incomplete provider data was accepted');
assert(globalThis.calendarInspectionData(['var page = true;\nwindow.__data__ = {"basic":{"userId":"fixture"}};']).basic.userId === 'fixture',
    'A harmless prelude prevented reading the server data island');
assert(globalThis.calendarInspectionData(['/* window.__data__ = {"basic":{"userId":"fake"}}; */\nwindow.__data__ = {"basic":{"userId":"real"}};']).basic.userId === 'real',
    'Comment text was mistaken for authenticated server data');
assert(globalThis.calendarInspectionData(['window.__data__ = {"basic":{}};\nwindow.__data__ = {"basic":{}};']) === null,
    'Ambiguous repeated assignments were accepted');
const parts = globalThis.calendarInspectionData([
    'var page = true; window.__data__ = {};',
    'window.__data__.basic = {"userId":"fixture","currUserId":"fixture","accountId":"organization","isAdminView":false};',
    'window.__data__["profile"] = {"displayName":"Fixture"};',
]);
assert(parts.basic.accountId === 'organization' && parts.profile.displayName === 'Fixture',
    'Separate server data islands were not combined');
print('Conference inspection schema: privacy, dynamic keys, arrays and bounded recursion passed');

// Exercise the actual browser probe, replacing only its external page/network
// boundary. The response layout follows Zoom's published profile-menu wrapper.
const responseText = JSON.stringify({errorCode: 0, result: {
    userInfo: {displayName: 'NeverLogThisName', displayEmail: 'private@example.org'},
}});
const settingsResponse = JSON.stringify({featureOptions: JSON.stringify([{options: [
    {featureId: 'calendarBidirectionalSync', value: true, locked: false, displayName: 'NeverLogThisName', featureName: 'Bidirectional sync for Zoom meeting data between Zoom web portal and calendars'},
]}])});
let settingsReads = 0;
let scheduleReads = 0;
const scheduleResponse = JSON.stringify({errorCode: 0, result: {meeting: {topic: {value: 'NeverLogThisTitle'}, syncMeetingToCalendar: {value: false}}}});
globalThis.fetch = async (url, options) => {
    assert(['/profile/menu', '/profile/setting_json?tab=zoomMailCalendar', '/rest/meeting/schedule'].includes(url) && options.method === 'GET', 'Probe attempted an unexpected or mutating request');
    assert(options.credentials === 'same-origin' && options.redirect === 'error', 'Profile request escaped its origin');
    let read = false;
    if (url === '/profile/setting_json?tab=zoomMailCalendar')
        settingsReads++;
    if (url === '/rest/meeting/schedule')
        scheduleReads++;
    return {status: 200, headers: {get: () => 'application/json'}, body: {getReader: () => ({
        async read() {
            if (read)
                return {done: true};
            read = true;
            return {done: false, value: new TextEncoder().encode(url === '/profile/menu' ? responseText : url === '/rest/meeting/schedule' ? scheduleResponse : settingsResponse)};
        },
    })}};
};
globalThis.document = {querySelectorAll: selector => selector === 'iframe' ? [{
    src: 'https://us02web.zoom.us/fe/meeting/schedule?token=NeverLogThisToken',
    contentDocument: {querySelectorAll: () => [{src: 'https://st1.zoom.us/fe-static/meeting-v3/js/frame.fixture.js'}]},
    contentWindow: {performance: {getEntriesByType: () => []}},
}] : selector === 'script[src]' ? [
    {src: 'https://st1.zoom.us/fe-static/fe-user-profile/js/app.fixture.js'},
    {src: 'https://st1.zoom.us/fe-static/meeting-v3/assets/schedule.fixture.js'},
    {src: 'https://st1.zoom.us/static/6.3.0/js/meeting/schedule.min.js'},
    {src: 'https://st1.zoom.us/static/6.3.0/js/meeting/app.min.js?version=1.2.3'},
    {src: 'https://st1.zoom.us/static/6.3.0-build/js/meeting/index.js?_=12345'},
    {src: 'https://st1.zoom.us/static/6.3.0/js/meeting/locale.js?locale=en-US&token=NeverLogThisToken'},
    {src: 'https://st1.zoom.us/static/js/meeting/schedule.js?v=1'},
    {src: 'https://st1.zoom.us/static/fe/meeting/js/schedule.js?v=1'},
    {src: 'https://us02st1.zoom.us/static/fe/meeting/js/schedule.js?v=1'},
    {src: 'https://us02st3.zoom.us/fe-static/fe_meeting_v3/js/schedule.js?v=1'},
    {src: 'https://st1.zoom.us/fe-static/fe-user-profile/js/app.js?token=NeverLogThisToken'},
    {src: 'https://private.example.org/NeverLogThisName.js'},
] : [{textContent:
    "window.microsDatas = {userId: 'NeverLogThisUser', accountId: 'NeverLogThisAccount'}; import('https://st1.zoom.us/fe-static/meeting/js/inline.fixture.js');"}]};
globalThis.__data__ = {
    basic: {userId: 'NeverLogThisUser', currUserId: 'NeverLogThisUser', accountId: 'NeverLogThisAccount', isAdminView: false},
    profile: {displayName: 'NeverLogThisName'},
};
globalThis.performance = {getEntriesByType: () => [
    {name: 'https://st1.zoom.us/fe-static/meeting/js/scheduler.fixture.js'},
    {name: 'https://st1.zoom.us/fe-static/meeting/js/app.js?token=NeverLogThisToken'},
]};
const probeFile = Gio.File.new_for_uri(import.meta.url).get_parent().get_parent()
    .get_child('tools').get_child('conference-zoom-inspect.js');
const [, probeBytes] = probeFile.load_contents(null);
const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
const output = await new AsyncFunction(new TextDecoder().decode(probeBytes))();
const inspection = JSON.parse(output);
assert(inspection.apiSuccess === true, 'Authenticated profile-menu success was not reported');
assert(inspection.inlineIdentityFields.userId === true, 'Inline user identity field presence was lost');
assert(inspection.publicScripts?.length === 15, 'Public script metadata was missing or leaked private URLs');
assert(inspection.publicScripts.every(url => !url.includes('?') && !url.includes('#')), 'Asset metadata retained query parameters');
assert(inspection.providerFrames?.[0] === 'https://us02web.zoom.us/fe/meeting/schedule', 'Provider frame route was not safely identified');
assert(inspection.publicScripts[0] === 'https://st1.zoom.us/fe-static/fe-user-profile/js/app.fixture.js', 'Unexpected asset URL escaped filtering');
assert(inspection.selfProfile === true && inspection.runtimeProfileShape.fields.basic.fields.userId.type === 'string',
    'Runtime account structure was not inspected safely');
assert(!output.includes('NeverLogThis') && !output.includes('private@example.org'), 'Probe leaked profile values');
globalThis.dataModel = {featureLevel: 'user', isAdminView: false};
const settingsOutput = await new AsyncFunction(new TextDecoder().decode(probeBytes))();
const settingsInspection = JSON.parse(settingsOutput);
assert(settingsReads === 1 && settingsInspection.syncFeatures?.[0].featureId === 'calendarBidirectionalSync', 'User calendar-sync feature metadata was not inspected');
assert(settingsInspection.syncFeatures[0].bidirectionalCaption === true, 'Documented bidirectional control was not identified');
assert(!settingsOutput.includes('NeverLogThis'), 'Settings probe leaked profile values');
globalThis.dataModel.isAdminView = true;
await new AsyncFunction(new TextDecoder().decode(probeBytes))();
assert(settingsReads === 1, 'Settings inspection entered an administrator view');
globalThis.setData = {model: 'meeting'};
globalThis.dataModel = {source: '', userId: 'NeverLogThisUser'};
globalThis.document.querySelector = () => ({});
const scheduleOutput = await new AsyncFunction(new TextDecoder().decode(probeBytes))();
const scheduleInspection = JSON.parse(scheduleOutput);
assert(scheduleReads === 1 && scheduleInspection.scheduleShape.fields.result.fields.meeting.fields.topic.fields.value.type === 'string',
    'Normal-user draft schedule schema was not inspected');
assert(!scheduleOutput.includes('NeverLogThis'), 'Draft inspection leaked user values');
assert(scheduleInspection.draftSyncFields?.[0].field === 'syncMeetingToCalendar', 'Technical draft sync field metadata was omitted');
globalThis.dataModel.source = 'user';
await new AsyncFunction(new TextDecoder().decode(probeBytes))();
assert(scheduleReads === 1, 'Draft inspection entered a delegated-user view');
print('Zoom read-only probe: request boundary, response structure and privacy passed');
