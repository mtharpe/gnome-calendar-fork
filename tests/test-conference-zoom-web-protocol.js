// SPDX-License-Identifier: GPL-3.0-or-later
import Gio from 'gi://Gio';
import GLib from 'gi://GLib';

const source = Gio.File.new_for_uri(import.meta.url).get_parent().get_parent()
    .get_child('src').get_child('conferencing').get_child('providers').get_child('zoom-web-protocol.js');
const [, bytes] = source.load_contents(null);
const protocol = new Function('return (\n' + new TextDecoder().decode(bytes) + '\n);')();
function assert(condition, message) {
    if (!condition)
        throw new Error(message);
}
function profile() {
    return {
        basic: {userId: 'host-A', currUserId: 'host-A', accountId: 'organization-A', isAdminView: false},
        profile: {displayName: 'Fixture host', fullName: 'Fixture full name'},
        signIN: {signInEmail: {snsEmail: 'host@example.test'}},
    };
}
const identity = protocol.identity(profile());
assert(identity.subject === 'host-A' && identity.organization === 'organization-A', 'Host/organization were not bound');
assert(identity.email === 'host@example.test' && identity.name === 'Fixture host', 'Display data was lost');
let data = profile();
data.basic.currUserId = 'host-B';
assert(protocol.identity(data).error === 'identity_mismatch', 'Another user profile was accepted');
data = profile();
data.basic.isAdminView = true;
assert(protocol.identity(data).error === 'identity_mismatch', 'An admin view was treated as the signed-in host');
data = profile();
data.basic.accountId = '';
assert(protocol.identity(data).error === 'unsupported', 'Missing organization was accepted');
data = profile();
data.basic.userId = data.basic.currUserId = '../other-host';
assert(protocol.identity(data).error === 'unsupported', 'Invalid host identity was accepted');
assert(protocol.identity(null).error === 'auth_required', 'Missing sign-in was not recognized');
data = profile();
data.profile.displayName = '';
assert(protocol.identity(data).name === 'Fixture full name', 'Full-name fallback was lost');
print('Zoom web protocol: normal-user identity, organization binding, wrong host/admin rejection passed');

function policy(value = false) {
    return {featureOptions: JSON.stringify([{options: [{featureId: 'CalendarEventSyncBackToMeeting', value, locked: {value: false}}]}])};
}
function draft() {
    const field = value => ({value, show: true, disabled: false, childParams: null});
    return {errorCode: 0, result: {meeting: {
        scheduleFor: field('host-A'), topic: field(null), startDate: field('01/01/2030'),
        startTime: field('10:00'), startTime2: field('AM'), duration: field(30), timezone: field('UTC'),
        meetingId: field(true), recurring: field(null), recurringType: field('DAILY'),
        recurringRepeat: field('1'), recurringOccurs: field(''), recurringEndDate: field(''), invitee: field(null), alternativeHost: field(''),
        passcode: {...field(true), childParams: {meetingPasscode: field('fixture-password')}},
    }}};
}
const model = {userId: 'host-A', source: '', formDate: 'MM/dd/yyyy', hourUnit: 12};
const request = {title: 'Calendar fixture', startDate: '2030-12-05', startTime: '13:05',
    duration: 45, timezone: 'America/New_York', recurring: false};
const prepared = protocol.prepareCreate(draft(), model, {subject: 'host-A'}, request, policy());
assert(!prepared.error && prepared.payload.topic.value === request.title, 'Meeting title was not prepared');
assert(prepared.payload.startDate.value === '12/05/2030' && prepared.payload.startTime.value === '1:05' &&
    prepared.payload.startTime2.value === 'PM' && prepared.payload.duration.value === 45 &&
    prepared.payload.timezone.value === request.timezone, 'Date, time or timezone was lost');
assert(prepared.payload.meetingId.value === false && prepared.payload.recurring.value === false, 'A PMI or recurring meeting was prepared');
assert(prepared.payload.passcode.childParams.meetingPasscode.value === 'fixture-password', 'Provider security defaults changed');
assert(prepared.payload.frontParam.targetUserId === null && prepared.payload.frontParam.groupId === '', 'Delegated scheduling was introduced');
assert(protocol.prepareCreate(draft(), model, {subject: 'host-B'}, request, policy()).error === 'identity_mismatch', 'Wrong account was prepared');
assert(protocol.prepareCreate(draft(), {...model, source: 'user'}, {subject: 'host-A'}, request, policy()).error === 'identity_mismatch', 'Delegated page was accepted');
assert(protocol.prepareCreate(draft(), model, {subject: 'host-A'}, request, policy(true)).error === 'calendar_sync_enabled', 'Bidirectional sync could create a duplicate');
assert(protocol.prepareCreate(draft(), model, {subject: 'host-A'}, request, {}).error === 'unsupported', 'Unknown sync state was accepted');
data = draft();
data.result.meeting.scheduleFor.value = 'host-B';
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error === 'identity_mismatch', 'Another scheduled host was accepted');
data = draft();
data.result.meeting.meetingId.disabled = true;
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error === 'unsupported', 'A forced personal meeting ID was accepted');
data = draft();
data.result.meeting.invitee.value = [{email: 'unexpected@example.test'}];
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error === 'unsupported', 'Unrequested recipients were accepted');
data = draft();
data.result.meeting.invitee.childParams = {switcher: {value: true}, channel: {value: []}, phoneNumberList: {value: []}};
assert(!protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error, 'An empty enabled invitee editor was treated as an invitation');
data.result.meeting.invitee.childParams.phoneNumberList.value = ['+15555550100'];
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error === 'unsupported', 'Hidden phone invitees were accepted');
data.result.meeting.invitee.childParams.phoneNumberList.value = [];
data.result.meeting.invitee.childParams.channel.value = [{channelId: 'fixture-channel'}];
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error === 'unsupported', 'Hidden channel invitees were accepted');
assert(protocol.prepareCreate(draft(), {...model, formDate: 'dd/MM/yyyy'}, {subject: 'host-A'}, request, policy()).payload.startDate.value === '05/12/2030', 'Day-first locale was lost');
assert(protocol.prepareCreate(draft(), model, {subject: 'host-A'}, {...request, startDate: '2030-02-30'}, policy()).error === 'unsupported', 'Invalid date was prepared');
assert(protocol.prepareCreate(draft(), {...model, formDate: 'unknown'}, {subject: 'host-A'}, request, policy()).detail === 'date_format', 'Unsupported format diagnosis was lost');
const seriesPrepared = protocol.prepareCreate(draft(), model, {subject: 'host-A'}, {...request, recurring: true}, policy());
assert(!seriesPrepared.error && seriesPrepared.payload.recurring.value === true && seriesPrepared.payload.recurringType.value === 'CLASSIC',
    'A calendar series did not receive a shared recurring Zoom link');
data = draft();
data.result.meeting.recurringType.disabled = true;
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, {...request, recurring: true}, policy()).error === 'unsupported',
    'A locked fixed-time recurrence policy was overridden');
for (const timezone of ['Mars/Phobos', 'Etc/UTC/extra', 'UTC+25'])
    assert(protocol.prepareCreate(draft(), model, {subject: 'host-A'}, {...request, timezone}, policy()).error === 'unsupported', 'An unknown timezone was prepared');
data = draft();
data.result.meeting.timezone.disabled = true;
assert(protocol.prepareCreate(data, model, {subject: 'host-A'}, request, policy()).error === 'unsupported', 'A locked required field was overridden');
assert(protocol.calendarPolicy(policy('false')).error === 'unsupported', 'An unknown policy value type was accepted');
assert(protocol.calendarPolicy({...policy(), errorCode: 201}).error === 'unsupported', 'An unauthenticated settings response was accepted');
const reads = [];
function jsonResponse(data) {
    const bytes = new TextEncoder().encode(JSON.stringify(data));
    let done = false;
    return {status: 200, headers: {get: () => 'application/json'}, body: {getReader: () => ({
        async read() {
            if (done) return {done: true};
            done = true;
            return {done: false, value: bytes};
        },
    })}};
}
async function readFixture(url, options) {
    reads.push(url);
    assert(['/rest/meeting/schedule', '/profile/setting_json?tab=zoomMailCalendar'].includes(url) && options.method === 'GET' &&
        options.redirect === 'error' && options.credentials === 'same-origin', 'Preflight attempted an unsafe request');
    return jsonResponse(url === '/rest/meeting/schedule' ? draft() : policy());
}
const preflight = await protocol.preflight(model, {subject: 'host-A'}, request, readFixture);
assert(!preflight.error && reads.length === 2 && preflight.payload.topic.value === request.title, 'Read-only preflight did not prepare a valid draft');
assert((await protocol.preflight({...model, userId: 'host-B'}, {subject: 'host-A'}, request, readFixture)).error === 'identity_mismatch' && reads.length === 2,
    'Wrong identity performed preflight requests');
assert((await protocol.calendarPolicyFromSession(readFixture)).copySafe === true, 'Read-only calendar policy query failed');

// #71: Zoom renames its scheduler module with each deploy. Calendar finds the
// module on the page by its place, then its request wrapper by reviewed source
// (zoom-web-protocol.js normalizeSource, SHA-256), without calling anything in
// the module. GJS has no Web Crypto: the page's digest gets GLib's SHA-256.
const sha256 = text => GLib.compute_checksum_for_string(GLib.ChecksumType.SHA256, text, -1);
const fingerprint = text => sha256(protocol.normalizeSource(text));
if (typeof globalThis.crypto?.subtle?.digest !== 'function') {
    Object.defineProperty(globalThis, 'crypto', {configurable: true, value: {subtle: {async digest(algorithm, data) {
        assert(algorithm === 'SHA-256', `Unexpected digest ${algorithm}`);
        const hex = GLib.compute_checksum_for_bytes(GLib.ChecksumType.SHA256, new GLib.Bytes(data));
        return new Uint8Array(hex.match(/../g).map(pair => parseInt(pair, 16))).buffer;
    }}}});
}
// Stand-ins for a scheduler module's exports, as source text: each call is
// traced, so verification can show that it calls nothing.
const trace = [];
const make = text => new Function('trace', `return ${text}`)(trace);
const reviewedText = 'function Fa(e,t=!1,a=!1){return trace.push(["wrapper",e,t,a]),async n=>(trace.push(["save"]),{status:!1})}';
const rebuiltText = 'function Q7(x,y=!1,z=!1){return trace.push(["wrapper",x,y,z]),async w=>(trace.push(["save"]),{status:!1})}';
const changedText = reviewedText.replace('t=!1', 't=!0');
const fixturePrefix = 'https://st1.zoom.us/fe-static/fixture/js/app.';
const reviewedModule = {prefix: fixturePrefix, wrappers: fingerprint(reviewedText)};
const rebuilt = make(rebuiltText);
const decoy = make('function Kd(e){return trace.push(["decoy",e]),async()=>({})}');

const reportFile = Gio.File.new_for_uri(import.meta.url).get_parent().get_parent()
    .get_child('tools').get_child('conference-zoom-preflight.js');
const [, reportBytes] = reportFile.load_contents(null);
globalThis.setData = {model: 'meeting'};
globalThis.dataModel = model;
globalThis.document = {querySelector: () => ({}), querySelectorAll: () => [{type: 'module', src: `${fixturePrefix}Fixture0.js?v=1`}]};
globalThis.fetch = readFixture;
const AsyncFunction = Object.getPrototypeOf(async function () {}).constructor;
const runReport = namespace => new AsyncFunction('protocol', 'expected', 'loadClient', new TextDecoder().decode(reportBytes))(protocol,
    {subject: 'host-A', module: reviewedModule}, async url => {
        assert(url.endsWith('?v=1'), 'Loaded module cache query was discarded');
        return namespace;
    });
const reportText = await runReport({K: decoy, B: rebuilt});
const report = JSON.parse(reportText);
assert(report.creationPreflightSupported === true && report.identityMatches === true, 'Read-only draft report did not confirm preparation');
assert(report.providerClientAvailable === true, 'Loaded first-party API client was not checked');
const unreviewedReport = JSON.parse(await runReport({K: make(changedText)}));
assert(unreviewedReport.providerClientAvailable === false && unreviewedReport.reasonDetail === 'provider_client',
    'The preflight accepted an unreviewed request wrapper');
assert(trace.length === 0, 'The preflight called into the scheduler module');
assert(!reportText.includes('host-A') && !reportText.includes('fixture-password') && !reportText.includes('Calendar fixture'), 'Preflight report leaked draft or identity values');
const disableFile = reportFile.get_parent().get_child('conference-zoom-disable-sync.js');
const [, disableBytes] = disableFile.load_contents(null);
const settingState = {enabled: true, locked: false, clicks: 0};
const checkbox = {type: 'checkbox', checked: true, disabled: false, click() {
    settingState.clicks++;
    settingState.enabled = false;
    checkbox.checked = false;
}};
globalThis.dataModel = {featureLevel: 'user', isAdminView: false, objectId: 'host-A'};
globalThis.document = {querySelector: () => checkbox, querySelectorAll: () => []};
const settingProtocol = {calendarPolicyFromSession: async () => ({
    ...(settingState.enabled ? {error: 'calendar_sync_enabled', locked: settingState.locked} : {copySafe: true}),
})};
const runDisable = () => new AsyncFunction('protocol', 'expected', new TextDecoder().decode(disableBytes))(settingProtocol, {subject: 'host-A'}).then(JSON.parse);
assert((await runDisable()).confirmed === true && settingState.clicks === 1, 'Approved setting change was not verified');
assert((await runDisable()).changed === false && settingState.clicks === 1, 'Already disabled sync was toggled again');
settingState.enabled = true;
settingState.locked = true;
checkbox.checked = true;
assert((await runDisable()).reason === 'admin_locked' && settingState.clicks === 1, 'Administrator policy was overridden');
globalThis.dataModel.objectId = 'host-B';
assert((await runDisable()).reason === 'identity_mismatch' && settingState.clicks === 1, 'Another account setting was changed');
const owner = {subject: 'host-A', issuer: 'https://zoom.us/accounts/organization-A'};
let submissions = 0;
let saveResult = {mn: 12345678901, joinLink: 'https://us02web.zoom.us/j/12345678901?pwd=participant', hostId: 'host-A'};
let failSave = false;
const client = {K(path, json) {
    assert(path === '/rest/meeting/save' && json === true, 'Unexpected native website endpoint');
    return async payload => {
        submissions++;
        assert(payload.topic.value === request.title && payload.frontParam.targetUserId === null, 'Prepared request was not used');
        if (failSave) throw new Error('NeverLogThisToken');
        return saveResult;
    };
}};
let readBackHost = 'host-A';
let readBackReads = 0;
let readBackOmitHost = false;
const readBackFetch = async (url, options) => {
    if (url === '/rest/meeting/schedule?meetingNumber=12345678901') {
        readBackReads++;
        assert(options.method === 'GET' && options.credentials === 'same-origin' && options.redirect === 'error', 'Read-back escaped its account');
        const value = draft();
        const meeting = value.result.meeting;
        meeting.scheduleFor.value = readBackOmitHost ? undefined : readBackHost;
        meeting.topic.value = request.title;
        meeting.startDate.value = '12/05/2030';
        meeting.startTime.value = '1:05';
        meeting.startTime2.value = 'PM';
        meeting.timezone.value = request.timezone;
        meeting.meetingId.value = false;
        return jsonResponse(value);
    }
    return readFixture(url, options);
};
const created = await protocol.create(model, owner, request, client, readBackFetch);
assert(!created.error && created.remoteId === '12345678901' && created.ownerSubject === owner.subject && created.ownerIssuer === owner.issuer && submissions === 1 && readBackReads === 1,
    'Website creation did not return one owned participant resource');
const blocked = await protocol.create({...model, userId: 'host-B'}, owner, request, client, readBackFetch);
assert(blocked.error === 'identity_mismatch' && submissions === 1, 'Wrong host submitted a meeting');
const syncEnabled = (url, options) => url === '/profile/setting_json?tab=zoomMailCalendar' ? Promise.resolve(jsonResponse(policy(true))) : readFixture(url, options);
assert((await protocol.create(model, owner, request, client, (u, o) => u === '/profile/setting_json?tab=zoomMailCalendar' ? syncEnabled(u, o) : readBackFetch(u, o))).error === 'calendar_sync_enabled' && submissions === 1, 'Enabled calendar sync submitted a meeting');
saveResult = {mn: 12345678901, joinLink: 'https://us02web.zoom.us/j/12345678901?pwd=participant'};
const noSaveHost = await protocol.create(model, owner, request, client, readBackFetch);
assert(!noSaveHost.error && noSaveHost.ownerSubject === 'host-A' && noSaveHost.readBack.host === 'host-A' &&
    noSaveHost.readBack.topic === request.title && noSaveHost.readBack.startDate === '2030-12-05' &&
    noSaveHost.readBack.startTime === '13:05' && noSaveHost.readBack.timezone === request.timezone,
'ownerSubject comes from read-back host');
readBackHost = 'host-B';
const foreign = await protocol.create(model, owner, request, client, readBackFetch);
assert(foreign.ownerSubject === 'host-B', 'ownerSubject was echoed from the expected subject instead of the read-back host');
readBackHost = 'host-A';
readBackOmitHost = true;
assert((await protocol.create(model, owner, request, client, readBackFetch)).error === 'unknown_outcome', 'createdResource without host id is rejected');
readBackOmitHost = false;
const failedRead = async (url, options) => url.startsWith('/rest/meeting/schedule?meetingNumber=') ? {status: 500, headers: {get: () => 'application/json'}} : readFixture(url, options);
assert((await protocol.create(model, owner, request, client, failedRead)).error === 'unknown_outcome', 'A missing read-back was adopted');
saveResult = {mn: 12345678901, joinLink: 'https://us02web.zoom.us/j/12345678901?pwd=participant', hostId: 'host-A'};
saveResult = {...saveResult, hostId: 'host-B'};
assert((await protocol.create(model, owner, request, client, readBackFetch)).error === 'unknown_outcome' && submissions === 6, 'An unexpected owner was accepted or retried');
saveResult = {mn: 12345678901, joinLink: 'https://zoom.us/s/12345678901?zak=NeverLogThisToken'};
assert((await protocol.create(model, owner, request, client, readBackFetch)).error === 'unknown_outcome' && submissions === 7, 'A host start link was accepted');
failSave = true;
const lostSave = await protocol.create(model, owner, request, client, readBackFetch);
assert(lostSave.error === 'unknown_outcome' && submissions === 8 && !JSON.stringify(lostSave).includes('NeverLogThis'), 'A lost save was retried or leaked a provider error');
const resource = {remoteId: '12345678901', joinUri: 'https://zoom.us/j/12345678901?pwd=participant', ownerSubject: owner.subject, ownerIssuer: owner.issuer};
let resourceHost = 'host-A';
const ownedFetch = async (url, options) => {
    if (url === '/rest/meeting/schedule?meetingNumber=12345678901') {
        assert(options.method === 'GET' && options.credentials === 'same-origin' && options.redirect === 'error', 'Ownership read escaped its account');
        const value = draft();
        value.result.meeting.scheduleFor.value = resourceHost;
        value.result.meeting.meetingId.value = false;
        return jsonResponse(value);
    }
    return readFixture(url, options);
};
assert(!(await protocol.inspect(model, owner, resource, ownedFetch)).error, 'Owned resource inspection failed');
resourceHost = 'host-B';
assert((await protocol.inspect(model, owner, resource, ownedFetch)).error === 'identity_mismatch', 'Another resource owner was accepted');
resourceHost = 'host-A';
let updates = 0;
let deletes = 0;
const lifecycleClient = {K(path, json, whole) {
    if (path === '/rest/meeting/save?meetingNumber=12345678901') {
        assert(json === true, 'Update did not use the normal JSON endpoint');
        return async payload => {
            updates++;
            assert(payload.frontParam.sendEmailToRegistrants === false && payload.frontParam.targetUserId === null, 'Update would notify registrants or change host');
            return {mn: 12345678901, joinLink: resource.joinUri, hostId: owner.subject};
        };
    }
    assert(path === '/meeting/delete' && json === false && whole === true, 'Unexpected delete endpoint or response mode');
    return async payload => {
        deletes++;
        assert(payload.id === resource.remoteId && payload.sendMail === false && payload.mailBody === '', 'Delete targeted another meeting or enabled mail');
        return {status: true, errorCode: 0};
    };
}};
assert(!(await protocol.update(model, owner, request, resource, lifecycleClient, ownedFetch)).error && updates === 1, 'Owned update did not run once');
assert((await protocol.remove(model, owner, resource, lifecycleClient, ownedFetch)).deleted === true && deletes === 1, 'Owned delete was not confirmed');
resourceHost = 'host-B';
assert((await protocol.remove(model, owner, resource, lifecycleClient, ownedFetch)).error === 'identity_mismatch' && deletes === 1, 'Wrong-owner deletion was attempted');
assert((await protocol.update(model, owner, request, resource, lifecycleClient, ownedFetch)).error === 'identity_mismatch' && updates === 1, 'Wrong-owner update was attempted');
resourceHost = 'host-A';
const seriesResource = {...resource, recurring: true};
const seriesFetch = async (url, options) => {
    if (url.startsWith('/rest/meeting/schedule?')) {
        const value = draft();
        value.result.meeting.meetingId.value = false;
        value.result.meeting.recurring.value = true;
        value.result.meeting.recurringType.value = 'CLASSIC';
        return jsonResponse(value);
    }
    return readFixture(url, options);
};
assert(!(await protocol.inspect(model, owner, seriesResource, seriesFetch)).error, 'An owned shared recurring link was rejected');
assert((await protocol.inspect(model, owner, resource, seriesFetch)).error === 'unsupported', 'An unexpected server recurrence change was accepted');
const seriesUpdated = await protocol.update(model, owner, {...request, recurring: true}, seriesResource, lifecycleClient, seriesFetch);
assert(!seriesUpdated.error && seriesUpdated.recurring === true, 'Recurring-series update lost its shared-link scope');
assert((await protocol.remove(model, owner, seriesResource, lifecycleClient, seriesFetch)).deleted === true, 'Exact recurring-series deletion failed');
print('Zoom web protocol: preparation, shared recurring links, sync, ownership, date/security and recipient guards passed');

// #59: each refusal names its check with a fixed detail from the set the native
// side allowlists (GcalConferenceRefusal). A refusal before the save never calls
// it; anything after the save stays unknown_outcome and names no check.
const allowlisted = new Set(['scheduler_page', 'scheduler_module_missing', 'scheduler_module_duplicate', 'scheduler_module_classic',
    'scheduler_import', 'provider_client', 'calendar_policy',
    'draft_schema', 'date_format', 'request_title', 'request_fields', 'timezone', 'personal_meeting_policy', 'recurring_policy',
    'unexpected_invitees', 'channel_invitees', 'alternative_hosts', 'registration',
    ...['topic', 'startDate', 'startTime', 'startTime2', 'duration', 'timezone', 'meetingId', 'recurring'].map(name => 'missing_' + name),
    ...['topic', 'startDate', 'startTime', 'startTime2', 'duration', 'timezone'].map(name => 'locked_' + name)]);
function refusedBy(result, detail, message) {
    assert(result?.error === 'unsupported' && result.detail === detail && allowlisted.has(detail) && Object.keys(result).length === 2,
        `${message}: expected ${detail}, got ${JSON.stringify(result)}`);
}
function prepare(changeDraft, changeRequest = {}, settings = policy(), changeModel = {}) {
    const value = draft();
    changeDraft?.(value.result.meeting, value);
    return protocol.prepareCreate(value, {...model, ...changeModel}, {subject: 'host-A'}, {...request, ...changeRequest}, settings);
}
for (const settings of [{}, {...policy(), errorCode: 201}, policy('false'), {featureOptions: '{'}, {featureOptions: '{}'},
    {featureOptions: 'x'.repeat(1024 * 1024 + 1)}, {featureOptions: JSON.stringify([{options: []}])}])
    refusedBy(prepare(undefined, {}, settings), 'calendar_policy', 'Unreadable calendar sync setting');
refusedBy(prepare((meeting, value) => {
    value.errorCode = 1;
}), 'draft_schema', 'Draft with an error');
refusedBy(prepare(undefined, {}, policy(), {formDate: 'unknown'}), 'date_format', 'Unknown date format');
for (const title of ['', '   ', 'x'.repeat(201), 'a\0b', undefined])
    refusedBy(prepare(undefined, {title}), 'request_title', 'Unusable title');
for (const change of [{startTime: '24:00'}, {startTime: '9:00'}, {duration: 0}, {duration: 1441}, {duration: 1.5},
    {recurring: 'no'}, {timezone: '../etc'}, {timezone: ''}])
    refusedBy(prepare(undefined, change), 'request_fields', 'Malformed request');
for (const timezone of ['Mars/Phobos', 'Etc/UTC/extra'])
    refusedBy(prepare(undefined, {timezone}), 'timezone', 'Unknown timezone');
refusedBy(prepare(meeting => {
    meeting.meetingId.disabled = true;
}), 'personal_meeting_policy', 'Forced personal meeting ID');
refusedBy(prepare(meeting => {
    meeting.recurring = {value: true, show: true, disabled: true};
}), 'recurring_policy', 'Forced recurrence');
refusedBy(prepare(meeting => {
    meeting.recurringType.disabled = true;
}, {recurring: true}), 'recurring_policy', 'Locked recurrence type');
refusedBy(prepare(meeting => {
    meeting.invitee.value = [{email: 'unexpected@example.test'}];
}), 'unexpected_invitees', 'Default invitees');
refusedBy(prepare(meeting => {
    meeting.channel = {value: [{channelId: 'fixture-channel'}]};
}), 'channel_invitees', 'Default channel');
refusedBy(prepare(meeting => {
    meeting.alternativeHost.value = 'alternative@example.test';
}), 'alternative_hosts', 'Default alternative host');
refusedBy(prepare(meeting => {
    meeting.registration = {value: true};
}), 'registration', 'Default registration');
for (const name of ['topic', 'startDate', 'startTime', 'startTime2', 'duration', 'timezone', 'meetingId', 'recurring']) {
    refusedBy(prepare(meeting => {
        delete meeting[name];
    }), 'missing_' + name, 'Missing form field');
}
for (const name of ['topic', 'startDate', 'startTime', 'startTime2', 'duration', 'timezone']) {
    refusedBy(prepare(meeting => {
        meeting[name].disabled = true;
    }), 'locked_' + name, 'Locked form field');
}
assert(protocol.calendarPolicy(policy(true)).error === 'calendar_sync_enabled' && !('detail' in protocol.calendarPolicy(policy(true))),
    'Enabled calendar sync was relabelled');

let refusalSaves = 0;
const countingClient = {K: () => async () => {
    refusalSaves++;
    return saveResult;
}};
function refusalFetcher(changeDraft, settings) {
    return async (url, options) => {
        assert(options.method === 'GET', 'A refusal fixture wrote to Zoom');
        if (url === '/rest/meeting/schedule') {
            const value = draft();
            changeDraft?.(value.result.meeting, value);
            return jsonResponse(value);
        }
        if (url === '/profile/setting_json?tab=zoomMailCalendar')
            return jsonResponse(settings);
        throw new Error('Unexpected fixture request');
    };
}
const createRefused = (changeDraft, changeRequest = {}, settings = policy(), client = countingClient) =>
    protocol.create(model, owner, {...request, ...changeRequest}, client, refusalFetcher(changeDraft, settings));
refusedBy(await createRefused(meeting => {
    meeting.registration = {value: true};
}), 'registration', 'Registration through create');
refusedBy(await createRefused(undefined, {title: ''}), 'request_title', 'Blank title through create');
refusedBy(await createRefused(undefined, {}, {}), 'calendar_policy', 'Unreadable sync setting through create');
refusedBy(await createRefused(meeting => {
    delete meeting.duration;
}), 'missing_duration', 'Missing duration through create');
refusedBy(await createRefused(meeting => {
    meeting.topic.disabled = true;
}), 'locked_topic', 'Locked title through create');
refusedBy(await createRefused(undefined, {}, policy(), {}), 'provider_client', 'Module without a client');
refusedBy(await createRefused(undefined, {}, policy(), {K: () => null}), 'provider_client', 'Client without a save function');
refusedBy(await createRefused(undefined, {}, policy(), {K: () => {
    throw new Error('NeverLogThisToken');
}}), 'provider_client', 'Client that throws');
assert(refusalSaves === 0, 'A refusal before the save called it');

// After the save, nothing is a refusal: a thrown save, an unusable reply or a
// failed read-back all stay unknown_outcome, once, without a detail.
const afterSave = [
    async () => {
        throw new Error('NeverLogThisToken');
    },
    async () => ({status: false}),
    async () => ({mn: 'not-a-meeting'}),
    async () => ({mn: 12345678901, joinLink: 'https://us02web.zoom.us/j/12345678901?pwd=participant', hostId: 'host-A'}),
];
for (const save of afterSave) {
    let calls = 0;
    const result = await createRefused(undefined, {}, policy(), {K: () => async payload => {
        calls++;
        return save(payload);
    }});
    assert(result.error === 'unknown_outcome' && !('detail' in result) && calls === 1 && !JSON.stringify(result).includes('NeverLogThis'),
        'An outcome after the save was relabelled as a refusal');
}

// #71: the module by its place on the page. The URL without query or fragment
// is the prefix, an 8-character content hash and ".js"; the found script's own
// src, query included, is what gets imported.
const placed = (src, type = 'module') => ({type, src});
const scriptFound = (scripts, module = reviewedModule) => protocol.schedulerScript(scripts, module);
assert(scriptFound([placed(`${fixturePrefix}Abcdef12.js?v=1#x`)]).src === `${fixturePrefix}Abcdef12.js?v=1#x`,
    'The module script was not found with its query');
assert(scriptFound([placed(`${fixturePrefix}-_9zZ0aA.js`)]).src === `${fixturePrefix}-_9zZ0aA.js`, 'A content hash with - or _ was not found');
for (const src of [`${fixturePrefix}Abcdef1.js`, `${fixturePrefix}Abcdef123.js`, `${fixturePrefix}Abcdef12.mjs`,
    `${fixturePrefix}Abcdef12.js.map`, `${fixturePrefix}Abc/ef12.js`, `${fixturePrefix.replace('/app.', '/other.')}Abcdef12.js`,
    'https://st1.zoom.us.example.test/fe-static/fixture/js/app.Abcdef12.js', `x${fixturePrefix}Abcdef12.js`])
    refusedBy(scriptFound([placed(src)]), 'scheduler_module_missing', `A script outside the module's place (${src})`);
refusedBy(scriptFound([]), 'scheduler_module_missing', 'A page without scripts');
refusedBy(scriptFound([placed(`${fixturePrefix}Abcdef12.js`)], {}), 'scheduler_module_missing', 'No module place');
refusedBy(scriptFound([placed(`${fixturePrefix}Abcdef12.js`)], {prefix: ''}), 'scheduler_module_missing', 'An empty module place');
refusedBy(scriptFound([placed(`${fixturePrefix}Abcdef12.js`), placed(`${fixturePrefix}Zyxwvu98.js`)]), 'scheduler_module_duplicate',
    'Two scheduler modules');
refusedBy(scriptFound([placed(`${fixturePrefix}Abcdef12.js`), placed(`${fixturePrefix}Abcdef12.js?copy=2`)]), 'scheduler_module_duplicate',
    'One scheduler module loaded twice');
refusedBy(scriptFound([placed(`${fixturePrefix}Abcdef12.js`, 'text/javascript')]), 'scheduler_module_classic', 'Only a classic script');
assert(scriptFound([placed(`${fixturePrefix}Abcdef12.js`, 'text/javascript'), placed(`${fixturePrefix}Abcdef12.js`)]).src ===
    `${fixturePrefix}Abcdef12.js`, 'A classic copy beside the module script hid it');

// The fingerprint ignores the names a minifier picks (up to three characters),
// and nothing else.
const minified = 'function Ab(e,t=!1){return n=>Xy(qz.post(e,t?JSON.stringify(n):Kd(n),{headers:{"X-Kind":t?"json":"form"}}),t)}';
const renamed = 'function Q7(a,b=!1){return c=>$o(W_.post(a,b?JSON.stringify(c):Ue(c),{headers:{"X-Kind":b?"json":"form"}}),b)}';
assert(protocol.normalizeSource(minified) === protocol.normalizeSource(renamed), 'A rebuild that only renames short names changed the fingerprint');
assert(protocol.normalizeSource(minified) === protocol.normalizeSource(minified.replace('{return', ' {\n    return ')),
    'Whitespace changed the fingerprint');
for (const [changed, what] of [
    [minified.replace('t=!1', 't=!0'), 'a default value'],
    [minified.replace('.post(', '.put('), 'a called property'],
    [minified.replace('JSON.stringify', 'JSON.parse'), 'a global function'],
    [minified.replace('JSON.', 'Json.'), 'a longer name'],
    [minified.replace('"json"', '"text"'), 'a string'],
    [minified.replace('{headers:', '{header:'), 'an object key'],
    [minified.replace('qz.post(e,', 'qz.post(t,'), 'which name is passed where'],
    [minified.replace(':Kd(n)', ':Kd(n,n)'), 'a call'],
])
    assert(protocol.normalizeSource(changed) !== protocol.normalizeSource(minified), `A change to ${what} kept the fingerprint`);

// The client: the one exported function whose source has a reviewed
// fingerprint, under any export name. Nothing in the module is called.
const clientOf = (namespace, module = reviewedModule) => protocol.schedulerClient(namespace, module, async text => sha256(text));
let found = await clientOf({K: decoy, B: rebuilt, a: 1, b: 'x', c: {}});
assert(found.K === rebuilt && Object.keys(found).length === 1, 'The reviewed wrapper was not found by its source under another name');
assert((await clientOf({A: rebuilt, B: rebuilt})).K === rebuilt, 'One wrapper exported twice was refused');
assert((await clientOf({B: rebuilt}, {...reviewedModule, wrappers: `${fingerprint(minified)},${reviewedModule.wrappers}`})).K === rebuilt,
    'A second reviewed fingerprint hid the first');
assert((await protocol.schedulerClient({B: rebuilt}, reviewedModule)).K === rebuilt, 'The page digest (Web Crypto) is not SHA-256');
const impostor = make('function Fb(){return trace.push(["impostor"]),async()=>({})}');
impostor.toString = () => reviewedText;
for (const [namespace, module, what] of [
    [{K: decoy}, reviewedModule, 'A module without the reviewed wrapper'],
    [{K: decoy, B: make(changedText)}, reviewedModule, 'A changed wrapper'],
    [{A: make(reviewedText), B: rebuilt}, reviewedModule, 'Two functions with the reviewed source'],
    [{K: impostor}, reviewedModule, 'A function that only claims the reviewed source'],
    [{K: make('class Fa{}')}, reviewedModule, 'A class'],
    [{get K() {
        throw new Error('NeverLogThis');
    }}, reviewedModule, 'An export that throws'],
    [null, reviewedModule, 'No module'],
    [{B: rebuilt}, {prefix: fixturePrefix}, 'No reviewed fingerprints'],
    [{B: rebuilt}, {...reviewedModule, wrappers: ''}, 'An empty fingerprint list'],
    [{B: rebuilt}, {...reviewedModule, wrappers: reviewedModule.wrappers.toUpperCase()}, 'An upper-case fingerprint'],
    [{B: rebuilt}, {...reviewedModule, wrappers: `${reviewedModule.wrappers},`}, 'A malformed fingerprint list'],
])
    refusedBy(await clientOf(namespace, module), 'provider_client', what);
refusedBy(await protocol.schedulerClient({B: rebuilt}, reviewedModule, async () => {
    throw new Error('NeverLogThis');
}), 'provider_client', 'A digest that fails');
assert(trace.length === 0, `Verification called into the module: ${JSON.stringify(trace)}`);

// The provider's own module place and reviewed fingerprints. Both builds
// reviewed so far, and any later rename at that place, are found; the wrapper
// check then decides whether one is used.
const pinFile = source.get_parent().get_child('gcal-conference-zoom-web.h');
const pinText = new TextDecoder().decode(pinFile.load_contents(null)[1]);
const productionPrefix = /#define\s+GCAL_ZOOM_WEB_SCHEDULER_MODULE_PREFIX\s+"([^"]+)"/.exec(pinText)?.[1] ?? '';
const productionWrappers = /#define\s+GCAL_ZOOM_WEB_SCHEDULER_WRAPPERS\s+"([^"]*)"/.exec(pinText)?.[1] ?? '';
assert(/^https:\/\/st1\.zoom\.us\/fe-static\/[\w/-]+\/app\.$/.test(productionPrefix), `Unexpected scheduler module place: ${productionPrefix}`);
assert(productionWrappers.split(',').every(value => /^[0-9a-f]{64}$/.test(value)), 'The reviewed wrapper fingerprints are malformed');
for (const name of ['DwJAi8fy', '-BR1nhCH', 'R3n4med0'])
    assert(protocol.schedulerScript([placed(`${productionPrefix}${name}.js`)], {prefix: productionPrefix}).src === `${productionPrefix}${name}.js`,
        `A scheduler module renamed by a deploy (${name}) was not found`);
// The WebKit test (run natively, outside CI) serves this wrapper, and the
// provider's fixture constructor accepts this fingerprint: they must agree.
const fixtureC = new TextDecoder().decode(Gio.File.new_for_uri(import.meta.url).get_parent()
    .get_child('test-conference-zoom-web.c').load_contents(null)[1]);
const fixtureLiteral = /static const char fixture_wrapper\[\] =\s*((?:"[^"\\]*"\s*)+);/.exec(fixtureC)?.[1] ?? '';
const fixtureWrapper = [...fixtureLiteral.matchAll(/"([^"\\]*)"/g)].map(([, piece]) => piece).join('');
const providerC = new TextDecoder().decode(source.get_parent().get_child('gcal-conference-zoom-web.c').load_contents(null)[1]);
const fixtureWrappers = /#define\s+ZOOM_WEB_FIXTURE_WRAPPERS\s+"([^"]*)"/.exec(providerC)?.[1];
assert(fixtureWrapper.startsWith('function ') && fingerprint(fixtureWrapper) === fixtureWrappers,
    'The WebKit fixture wrapper and the fixture fingerprint disagree');
assert(fingerprint(fixtureWrapper.replace('json=false', 'json=true')) !== fixtureWrappers, 'The WebKit fixture changed wrapper is reviewed');
// The maintainers' tool prints the same fingerprints from a bundle read as
// text: function declarations only, in export order.
const [bundleFile, bundleIo] = Gio.File.new_tmp('zoom-scheduler-XXXXXX.js');
bundleIo.get_output_stream().write_all(new TextEncoder().encode(
    `const Zz=1;${rebuiltText}function Kd(e={}){return e}export{Kd as K,Q7 as B,Zz as Z};`), null);
bundleIo.close(null);
const tool = Gio.Subprocess.new(['gjs', '-m', reportFile.get_parent().get_child('zoom-scheduler-fingerprints.js').get_path(),
    bundleFile.get_path()], Gio.SubprocessFlags.STDOUT_PIPE);
const [, toolOutput] = tool.communicate_utf8(null, null);
bundleFile.delete(null);
assert(tool.get_successful() && toolOutput === `K\tKd\t${fingerprint('function Kd(e={}){return e}')}\nB\tQ7\t${fingerprint(rebuiltText)}\n`,
    `The fingerprint tool disagrees with the provider: ${toolOutput}`);
print('Zoom web protocol: scheduler module discovery, reviewed-wrapper fingerprints and their fixtures passed');

// The outer page script, run as the provider runs it.
const operationFile = source.get_parent().get_child('zoom-web-operation.js');
const [, operationBytes] = operationFile.load_contents(null);
const protocolText = new TextDecoder().decode(bytes);
const operationText = new TextDecoder().decode(operationBytes);
const missingPrefix = 'resource:///org/gnome/calendar/tests/missing-scheduler.';
const createArgs = {action: 'create', module: {prefix: missingPrefix, wrappers: reviewedModule.wrappers}, expected: owner, request};
const runOperation = (fakeWindow, scripts, args = createArgs) => new AsyncFunction('window', 'document',
    `const protocol=(\n${protocolText}\n); const args=${JSON.stringify(args)};\n${operationText}`)(fakeWindow,
    {querySelector: () => ({}), querySelectorAll: () => scripts}).then(JSON.parse);
const scheduler = {setData: {model: 'meeting'}, dataModel: model};
const missingModule = `${missingPrefix}Missing1.js`;
const loaded = [placed(`${missingModule}?v=1`)];
refusedBy(await runOperation({setData: {model: 'webinar'}, dataModel: model}, loaded), 'scheduler_page', 'Another scheduler page');
refusedBy(await runOperation({dataModel: model}, loaded), 'scheduler_page', 'A page without scheduler data');
// Without exactly one module script loading a module at its place, the
// refusal names what the page holds instead.
refusedBy(await runOperation(scheduler, []), 'scheduler_module_missing', 'No scheduler module');
refusedBy(await runOperation(scheduler, [...loaded, placed(missingModule)]), 'scheduler_module_duplicate', 'Two scheduler modules');
refusedBy(await runOperation(scheduler, [placed(missingModule, 'text/javascript')]), 'scheduler_module_classic', 'A classic script');
// The same page script with its import of the found module replaced by a
// loader the test controls. (The WebKit test, outside CI, imports for real.)
const importCall = 'await import(found.src)';
assert(operationText.split(importCall).length === 2, 'The page script no longer imports the found module once');
const runLoaded = (scripts, load) => new AsyncFunction('window', 'document', 'loadScheduler',
    `const protocol=(\n${protocolText}\n); const args=${JSON.stringify({...createArgs, module: reviewedModule})};\n` +
    operationText.replace(importCall, 'await loadScheduler(found.src)'))(scheduler,
    {querySelector: () => ({}), querySelectorAll: () => scripts}, load).then(JSON.parse);
const loads = [];
const readsBefore = reads.length;
// A deploy renamed the module and its exports: Calendar saves once through the
// reviewed wrapper, never through K.
const renamedModule = `${fixturePrefix}R3n4med0.js?v=2`;
const saved = await runLoaded([placed(renamedModule)], async src => (loads.push(src), {K: decoy, B: rebuilt}));
assert(saved.error === 'unknown_outcome' && JSON.stringify(loads) === JSON.stringify([renamedModule]) && reads.length === readsBefore + 2,
    `A renamed scheduler module was not used: ${JSON.stringify(saved)}`);
assert(JSON.stringify(trace) === JSON.stringify([['wrapper', '/rest/meeting/save', true, false], ['save']]),
    `The save did not go once through the reviewed wrapper: ${JSON.stringify(trace)}`);
// A deploy that changed the wrapper is refused before any request.
trace.length = 0;
refusedBy(await runLoaded([placed(renamedModule)], async () => ({K: decoy, B: make(changedText)})), 'provider_client',
    'An unreviewed scheduler module');
assert(trace.length === 0 && reads.length === readsBefore + 2, 'An unreviewed scheduler module led to a request');
// How the protocol calls the client. client.K, Zoom's own POST wrapper
// (Ie(url, json, whole, blob) in the builds reviewed so far), is the only part
// of the module Calendar calls, in exactly these calls. The scheduler's own
// saves make the two save calls; the delete call is not in its bundle. A
// review of a new wrapper checks them (docs/development/zoom-refusal-diagnostics.md).
const clientCalls = [...protocolText.matchAll(/\bclient\??\.([A-Za-z_$][\w$]*)\s*\(([^)]*)\)/g)]
    .map(([, name, call]) => `${name}(${call})`);
assert(JSON.stringify(clientCalls) === JSON.stringify([
    "K('/rest/meeting/save', true)",
    "K('/rest/meeting/save?meetingNumber=' + resource.remoteId, true)",
    "K('/meeting/delete', false, true)",
]), `The scheduler module is used beyond its reviewed K calls: ${clientCalls.join('; ')}`);
assert([...protocolText.matchAll(/\bclient\??\.([A-Za-z_$][\w$]*)/g)].every(([, name]) => name === 'K'),
    'The protocol reads another property of the client');
// A classic copy beside the one module script changes nothing: it is imported.
refusedBy(await runOperation(scheduler, [...loaded, placed(missingModule, 'text/javascript')]), 'scheduler_import',
    'A scheduler module beside a classic copy');
refusedBy(await runOperation(scheduler, loaded), 'scheduler_import', 'An unloadable scheduler module');

// 24-hour clock support, unsupported hourUnit refusal, HTTP 500 HTML -> remote_failure,
// read-back meetingId/recurring checks, and zoom.com / multi-label subdomains.
const draft24 = draft();
delete draft24.result.meeting.startTime2;
const prep24 = protocol.prepareCreate(draft24, {...model, hourUnit: 24}, {subject: 'host-A'}, request, policy());
assert(!prep24.error && prep24.payload.startTime.value === '13:05', '24-hour schedule preparation failed');
refusedBy(prepare(undefined, {}, policy(), {hourUnit: 10}), 'date_format', 'Unsupported hourUnit was accepted');
refusedBy(prepare(undefined, {}, policy(), {hourUnit: undefined}), 'date_format', 'Missing hourUnit was accepted');
const htmlResponse = status => ({status, headers: {get: () => 'text/html'}, body: {getReader: () => ({async read() { return {done: true}; }})}});
assert((await protocol.preflight(model, {subject: 'host-A'}, request, async () => htmlResponse(500))).error === 'remote_failure',
    'HTTP 500 HTML page was misclassified as auth_required');
assert((await protocol.preflight(model, {subject: 'host-A'}, request, async () => htmlResponse(200))).error === 'auth_required',
    'HTTP 200 HTML login page was not classified as auth_required');
const save24 = {mn: 12345678901, joinLink: 'https://sub.company.zoom.com/j/12345678901?pwd=ok', hostId: 'host-A'};
const client24 = {K: () => async () => save24};
const fetch24 = async (url, options) => {
    if (url === '/rest/meeting/schedule?meetingNumber=12345678901') {
        const value = draft();
        delete value.result.meeting.startTime2;
        value.result.meeting.topic.value = request.title;
        value.result.meeting.startDate.value = '12/05/2030';
        value.result.meeting.startTime.value = '13:05';
        value.result.meeting.timezone.value = request.timezone;
        value.result.meeting.meetingId.value = false;
        value.result.meeting.recurring.value = true;
        value.result.meeting.recurringType.value = 'CLASSIC';
        return jsonResponse(value);
    }
    return readFixture(url, options);
};
const created24 = await protocol.create({...model, hourUnit: 24}, owner, {...request, recurring: true}, client24, fetch24);
assert(!created24.error && created24.readBack.startTime === '13:05' && created24.recurring === true,
    '24-hour zoom.com recurring create did not return server-confirmed recurring');
const fetchPmiReadBack = async (url, options) => {
    if (url === '/rest/meeting/schedule?meetingNumber=12345678901') {
        const value = draft();
        value.result.meeting.topic.value = request.title;
        value.result.meeting.startDate.value = '12/05/2030';
        value.result.meeting.startTime.value = '1:05';
        value.result.meeting.startTime2.value = 'PM';
        value.result.meeting.timezone.value = request.timezone;
        value.result.meeting.meetingId.value = true;
        return jsonResponse(value);
    }
    return readFixture(url, options);
};
assert((await protocol.create(model, owner, request, client24, fetchPmiReadBack)).error === 'unknown_outcome',
    'Read-back with PMI meetingId=true was adopted');
print('Zoom web protocol: refusal details, pre-save refusals without a save, post-save outcomes and the page script passed');
