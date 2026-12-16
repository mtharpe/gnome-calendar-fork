// SPDX-License-Identifier: GPL-3.0-or-later
(() => {
    'use strict';

    function identity(data) {
        if (!data || !data.basic)
            return {error: 'auth_required'};

        const basic = data.basic;
        if (basic.isAdminView !== false || basic.userId !== basic.currUserId)
            return {error: 'identity_mismatch'};

        const validId = value => typeof value === 'string' &&
            /^[A-Za-z0-9_-]{1,128}$/.test(value);
        if (!validId(basic.currUserId) || !validId(basic.accountId))
            return {error: 'unsupported'};

        const text = value => typeof value === 'string' && value.length <= 1024 ? value : '';
        return {
            subject: basic.currUserId,
            organization: basic.accountId,
            email: text(data.signIN?.signInEmail?.snsEmail),
            name: text(data.profile?.displayName) || text(data.profile?.fullName),
        };
    }

    // Observed in the personal /profile/setting_json?tab=zoomMailCalendar
    // response. Its caption is Zoom's documented bidirectional-sync setting.
    // Never alter a user/account setting as part of creating one conference.
    function calendarPolicy(response) {
        const unreadable = {error: 'unsupported', detail: 'calendar_policy'};
        if (response?.errorCode !== undefined && response.errorCode !== 0)
            return unreadable;
        const data = response?.result || response;
        if (!data || typeof data.featureOptions !== 'string')
            return unreadable;
        let categories;
        try {
            if (data.featureOptions.length > 1024 * 1024)
                return unreadable;
            categories = JSON.parse(data.featureOptions);
        } catch (_) {
            return unreadable;
        }
        if (!Array.isArray(categories))
            return unreadable;
        const controls = categories.flatMap(category => Array.isArray(category?.options) ? category.options : [])
            .filter(feature => feature?.featureId === 'CalendarEventSyncBackToMeeting');
        if (controls.length !== 1 || typeof controls[0].value !== 'boolean')
            return unreadable;
        return controls[0].value ? {error: 'calendar_sync_enabled', locked: controls[0].locked?.value === true} : {copySafe: true};
    }

    function formatDate(iso, format) {
        if (typeof iso !== 'string' || !/^\d{4}-\d{2}-\d{2}$/.test(iso))
            return null;
        const [year, month, day] = iso.split('-');
        const date = new Date(Date.UTC(+year, +month - 1, +day));
        if (+year < 1000 || date.getUTCFullYear() !== +year || date.getUTCMonth() !== +month - 1 || date.getUTCDate() !== +day)
            return null;
        const formats = {
            'MM/dd/yyyy': `${month}/${day}/${year}`, 'MM/DD/YYYY': `${month}/${day}/${year}`,
            'dd/MM/yyyy': `${day}/${month}/${year}`, 'DD/MM/YYYY': `${day}/${month}/${year}`,
            'yyyy-MM-dd': iso, 'YYYY-MM-DD': iso,
            'yyyy/MM/dd': `${year}/${month}/${day}`, 'YYYY/MM/DD': `${year}/${month}/${day}`,
            'dd.MM.yyyy': `${day}.${month}.${year}`, 'DD.MM.YYYY': `${day}.${month}.${year}`,
            'dd-MM-yyyy': `${day}-${month}-${year}`, 'DD-MM-YYYY': `${day}-${month}-${year}`,
            'MM-dd-yyyy': `${month}-${day}-${year}`, 'MM-DD-YYYY': `${month}-${day}-${year}`,
        };
        return Object.hasOwn(formats, format) ? formats[format] : null;
    }

    // Pure preparation only. Based on the public web-schedule-V3 cleanWithData
    // schema. The caller must verify the immutable profile organization first
    // and retain exclusive ownership of the connection throughout submission.
    function prepareCreate(draft, model, expected, request, settings) {
        if (!schedulerMatches(model, expected))
            return {error: 'identity_mismatch'};
        const policy = calendarPolicy(settings);
        if (policy.error)
            return policy;
        const meeting = draft?.errorCode === 0 && draft.result?.meeting;
        if (!meeting || typeof meeting !== 'object' || Array.isArray(meeting))
            return {error: 'unsupported', detail: 'draft_schema'};
        const host = meeting.scheduleFor?.value;
        if (typeof host !== 'string' || (host && host !== expected.subject))
            return {error: 'identity_mismatch'};
        const date = formatDate(request?.startDate, model.formDate);
        if (!date || (model.hourUnit !== 12 && model.hourUnit !== 24))
            return {error: 'unsupported', detail: 'date_format'};
        const hourUnit = model.hourUnit;
        if (typeof request.title !== 'string' || !request.title.trim() || request.title.length > 200 || request.title.includes('\0'))
            return {error: 'unsupported', detail: 'request_title'};
        if (typeof request.startTime !== 'string' || !/^([01]\d|2[0-3]):[0-5]\d$/.test(request.startTime) ||
            !Number.isInteger(request.duration) || request.duration < 1 || request.duration > 1440 || typeof request.recurring !== 'boolean' ||
            typeof request.timezone !== 'string' || !/^[A-Za-z0-9_+./-]{1,100}$/.test(request.timezone) || request.timezone.includes('..'))
            return {error: 'unsupported', detail: 'request_fields'};
        try {
            // Syntax alone admits nonexistent zones and could schedule at the
            // provider's fallback time. Require an actual timezone identifier.
            new Intl.DateTimeFormat('en-US', {timeZone: request.timezone});
        } catch (_) {
            return {error: 'unsupported', detail: 'timezone'};
        }
        const nonempty = value => value !== null && value !== undefined && value !== '' && !(Array.isArray(value) && value.length === 0);
        const restrictions = [
            ['personal_meeting_policy', meeting.meetingId?.disabled && meeting.meetingId.value],
            ['recurring_policy', meeting.recurring?.disabled && meeting.recurring.value],
            ['unexpected_invitees', nonempty(meeting.invitee?.value)],
            ['unexpected_invitees', nonempty(meeting.invitee?.childParams?.phoneNumberList?.value)],
            ['unexpected_invitees', nonempty(meeting.invitee?.childParams?.channel?.value)],
            ['channel_invitees', nonempty(meeting.channel?.value)],
            ['channel_invitees', nonempty(meeting.pmc?.childParams?.designateCMCToChannel?.childParams?.designateCMCToChannelInfo?.value)],
            ['alternative_hosts', nonempty(meeting.alternativeHost?.value)],
            ['registration', meeting.registration?.value === true],
        ];
        for (const [detail, blocked] of restrictions) {
            if (blocked)
                return {error: 'unsupported', detail};
        }
        const requiredFields = ['topic', 'startDate', 'startTime', ...(hourUnit === 12 ? ['startTime2'] : []), 'duration', 'timezone', 'meetingId', 'recurring'];
        for (const name of requiredFields) {
            if (!meeting[name] || typeof meeting[name] !== 'object' || Array.isArray(meeting[name]))
                return {error: 'unsupported', detail: 'missing_' + name};
        }
        const editableFields = ['topic', 'startDate', 'startTime', ...(hourUnit === 12 ? ['startTime2'] : []), 'duration', 'timezone'];
        const lockedField = editableFields.find(name => meeting[name].disabled === true);
        if (lockedField)
            return {error: 'unsupported', detail: 'locked_' + lockedField};
        if (request.recurring && (meeting.recurring.disabled === true || !meeting.recurringType ||
            typeof meeting.recurringType.value !== 'string' ||
            (meeting.recurringType.disabled === true && meeting.recurringType.value !== 'CLASSIC')))
            return {error: 'unsupported', detail: 'recurring_policy'};
        const forced = new Set(['scheduleFor', 'startDate', 'startTime', 'startTime2', 'duration', 'timezone', 'meetingId',
            'recurring', 'recurringType', 'recurringRepeat', 'recurringOccurs', 'recurringEndDate', 'publicEventList', 'registration']);
        const payload = Object.create(null);
        for (const [name, field] of Object.entries(meeting)) {
            if (field && typeof field === 'object' && !Array.isArray(field) && (field.show || forced.has(name))) {
                const clean = {...field};
                for (const key of ['show', 'disabled', 'dataOptions'])
                    delete clean[key];
                if (!field.childParams)
                    delete clean.childParams;
                if (name === 'audio') {
                    clean.childParams = Object.create(null);
                    for (const key of ['globalDialinCountries', 'isShowIncludeTollfreeNumber', 'otherTeleConf', 'reduceBitRateAudio', 'audioTspSetting'])
                        clean.childParams[key] = {value: field.childParams?.[key]?.value};
                }
                payload[name] = clean;
            } else {
                payload[name] = {value: null};
            }
        }
        const [hour, minute] = request.startTime.split(':');
        payload.topic.value = request.title;
        payload.startDate.value = date;
        if (hourUnit === 24) {
            payload.startTime.value = `${hour}:${minute}`;
        } else {
            payload.startTime.value = `${+hour % 12 || 12}:${minute}`;
            payload.startTime2.value = +hour >= 12 ? 'PM' : 'AM';
        }
        payload.duration.value = request.duration;
        payload.timezone.value = request.timezone;
        payload.meetingId.value = false;
        payload.recurring.value = request.recurring;
        // Calendar owns the series schedule and its exceptions. The observed
        // scheduler's CLASSIC mode supplies one reusable, non-PMI series link.
        if (request.recurring)
            payload.recurringType.value = 'CLASSIC';
        payload.frontParam = {groupId: '', targetUserId: null};
        return {payload};
    }

    function schedulerMatches(model, expected) {
        return typeof expected?.subject === 'string' && /^[A-Za-z0-9_-]{1,128}$/.test(expected.subject) &&
            model?.userId === expected.subject && model.source !== 'user' && !model.targetUserId;
    }

    async function readJson(response) {
        if (response.status === 401 || response.status === 403)
            throw {code: 'auth_required'};
        if (response.status < 200 || response.status >= 300)
            throw {code: 'remote_failure'};
        if (!(response.headers.get('Content-Type') || '').includes('application/json'))
            throw {code: 'auth_required'};
        const reader = response.body.getReader();
        const chunks = [];
        let size = 0;
        while (true) {
            const {done, value} = await reader.read();
            if (done)
                break;
            size += value.byteLength;
            if (size > 1024 * 1024) {
                await reader.cancel();
                throw {code: 'remote_failure'};
            }
            chunks.push(value);
        }
        const bytes = new Uint8Array(size);
        let offset = 0;
        for (const chunk of chunks) {
            bytes.set(chunk, offset);
            offset += chunk.byteLength;
        }
        return JSON.parse(new TextDecoder().decode(bytes));
    }

    async function preflight(model, expected, request, fetcher = globalThis.fetch) {
        if (!schedulerMatches(model, expected))
            return {error: 'identity_mismatch'};
        const options = {method: 'GET', credentials: 'same-origin', redirect: 'error', cache: 'no-store',
            headers: {'X-Requested-With': 'xmlhttprequest'}};
        try {
            const [draft, settings] = await Promise.all([
                fetcher('/rest/meeting/schedule', options).then(readJson),
                fetcher('/profile/setting_json?tab=zoomMailCalendar', options).then(readJson),
            ]);
            return prepareCreate(draft, model, expected, request, settings);
        } catch (error) {
            return {error: error?.code === 'auth_required' ? 'auth_required' : 'remote_failure'};
        }
    }

    async function calendarPolicyFromSession(fetcher = globalThis.fetch) {
        try {
            const response = await fetcher('/profile/setting_json?tab=zoomMailCalendar', {
                method: 'GET', credentials: 'same-origin', redirect: 'error', cache: 'no-store',
                headers: {'X-Requested-With': 'xmlhttprequest'},
            });
            return calendarPolicy(await readJson(response));
        } catch (error) {
            return {error: error?.code === 'auth_required' ? 'auth_required' : 'remote_failure'};
        }
    }

    function parseDate(text, format) {
        if (typeof text !== 'string' || typeof format !== 'string' || !/^[A-Za-z]{2,4}([-/.])[A-Za-z]{2,4}\1[A-Za-z]{2,4}$/.test(format))
            return null;
        const names = [];
        const pattern = format.replace(/yyyy|YYYY|MM|dd|DD|[-/.]/g, token => {
            if (/^[-/.]$/.test(token))
                return '\\' + token;
            names.push(token[0].toLowerCase());
            return token[0].toLowerCase() === 'y' ? '(\\d{4})' : '(\\d{2})';
        });
        const match = text.match(new RegExp('^' + pattern + '$'));
        if (!match || names.length !== 3 || new Set(names).size !== 3)
            return null;
        const part = Object.fromEntries(names.map((name, index) => [name, match[index + 1]]));
        const iso = `${part.y}-${part.m}-${part.d}`;
        return formatDate(iso, format) === text ? iso : null;
    }

    // The meeting as Zoom now stores it, normalized to the request's wire
    // format (ISO date, 24-hour time). Never derived from the request.
    function readBackFields(draft, model) {
        const meeting = draft?.errorCode === 0 && draft.result?.meeting;
        if (!meeting || typeof meeting !== 'object')
            return null;
        const hourUnit = model?.hourUnit;
        if (hourUnit !== 12 && hourUnit !== 24)
            return null;
        if (meeting.meetingId?.value !== false)
            return null;
        if (!meeting.recurring || typeof meeting.recurring !== 'object')
            return null;
        const recurring = meeting.recurring.value === true;
        if (!recurring && ![false, null].includes(meeting.recurring.value))
            return null;
        if (recurring && meeting.recurringType?.value !== 'CLASSIC')
            return null;
        const hostField = meeting.scheduleFor?.value ?? meeting.hostId?.value ?? meeting.host_id?.value ??
            meeting.hostId ?? meeting.host_id ?? draft.result.hostId ?? draft.result.host_id;
        const clock = typeof meeting.startTime?.value === 'string' && meeting.startTime.value.match(/^(\d{1,2}):([0-5]\d)$/);
        const date = parseDate(meeting.startDate?.value, model?.formDate);
        if (typeof hostField !== 'string' || !hostField || typeof meeting.topic?.value !== 'string' || !date || !clock ||
            typeof meeting.timezone?.value !== 'string')
            return null;
        let hour;
        if (hourUnit === 24) {
            if (+clock[1] < 0 || +clock[1] > 23)
                return null;
            hour = +clock[1];
        } else {
            const meridiem = meeting.startTime2?.value;
            if (!['AM', 'PM'].includes(meridiem) || +clock[1] < 1 || +clock[1] > 12)
                return null;
            hour = (+clock[1] % 12) + (meridiem === 'PM' ? 12 : 0);
        }
        return {host: hostField, topic: meeting.topic.value, startDate: date,
            startTime: `${String(hour).padStart(2, '0')}:${clock[2]}`, timezone: meeting.timezone.value, recurring};
    }

    async function readBackCreated(model, id, fetcher) {
        try {
            const draft = await readJson(await fetcher('/rest/meeting/schedule?meetingNumber=' + id, {
                method: 'GET', credentials: 'same-origin', redirect: 'error', cache: 'no-store',
                headers: {'X-Requested-With': 'xmlhttprequest'},
            }));
            return readBackFields(draft, model);
        } catch (_) {
            return null;
        }
    }

    function createdResource(result, model, expected) {
        const unknown = {error: 'unknown_outcome'};
        if (!result || typeof result !== 'object' || Array.isArray(result) || result.status === false ||
            (result.errorCode !== undefined && result.errorCode !== 0))
            return unknown;
        const rawId = result.mn;
        const id = typeof rawId === 'string' ? rawId : Number.isSafeInteger(rawId) ? String(rawId) : '';
        if (!/^[0-9]{9,11}$/.test(id) || id === String(model.pmi))
            return unknown;
        for (const name of ['hostId', 'host_id']) {
            if (result[name] !== undefined && result[name] !== expected.subject)
                return unknown;
        }
        const join = result.joinLink;
        const uri = typeof join === 'string' && join.length <= 4096 &&
            join.match(/^https:\/\/(?:[a-z0-9-]+\.)*zoom\.(?:us|com)\/j\/([0-9]{9,11})(?:\?([^#\s]*))?$/i);
        if (!uri || uri[1] !== id)
            return unknown;
        try {
            for (const parameter of (uri[2] || '').split('&')) {
                const name = decodeURIComponent(parameter.split('=')[0].replace(/\+/g, ' ')).toLowerCase();
                if (['zak', 'host_key', 'hostkey', 'start_url', 'starturl'].includes(name))
                    return unknown;
            }
        } catch (_) {
            return unknown;
        }
        return {remoteId: id, joinUri: join, ownerSubject: expected.subject, ownerIssuer: expected.issuer};
    }

    // #71: Zoom renames its scheduler module (app.<hash>.js) with each deploy,
    // so Calendar finds the module on the page and then its request wrapper by
    // source, never by name or by calling it. A function's source is compared
    // with names of up to three characters, the ones a minifier picks, renamed
    // in order of first use. A rebuild that only renames them keeps its
    // fingerprint. Any other change does not: code shape, a literal, a
    // property or a longer name such as JSON.
    const SOURCE_TOKEN = /`(?:\\[\s\S]|[^`\\])*`|"(?:\\[\s\S]|[^"\\])*"|'(?:\\[\s\S]|[^'\\])*'|[A-Za-z_$][\w$]*|\d[\w.]*|=>|\?\.|\.\.\.|[=!]==?|&&|\|\||\?\?|\S/g;
    const RESERVED_SHORT = new Set(['do', 'if', 'in', 'for', 'let', 'new', 'try', 'var']);
    function normalizeSource(text) {
        const tokens = String(text).match(SOURCE_TOKEN) ?? [];
        const names = new Map();
        return tokens.map((token, index) => {
            const before = tokens[index - 1];
            const property = before === '.' || before === '?.' ||
                (tokens[index + 1] === ':' && (before === '{' || before === ','));
            if (!/^[A-Za-z_$][\w$]{0,2}$/.test(token) || RESERVED_SHORT.has(token) || property)
                return token;
            if (!names.has(token))
                names.set(token, '$' + names.size);
            return names.get(token);
        }).join(' ');
    }

    async function sha256(text) {
        const bytes = new Uint8Array(await crypto.subtle.digest('SHA-256', new TextEncoder().encode(text)));
        return [...bytes].map(byte => byte.toString(16).padStart(2, '0')).join('');
    }

    // The scheduler module is loaded by exactly one module script whose URL,
    // without query or fragment, is module.prefix, an 8-character content hash
    // and ".js". Otherwise name what the page holds instead: none (missing),
    // more than one module script (duplicate), or only classic ones (classic).
    function schedulerScript(scripts, module) {
        const prefix = module?.prefix;
        const named = typeof prefix === 'string' && prefix.length > 0 ? [...scripts].filter(script => {
            const url = String(script?.src ?? '').split(/[?#]/)[0];
            return url.startsWith(prefix) && /^[A-Za-z0-9_-]{8}\.js$/.test(url.slice(prefix.length));
        }) : [];
        const modules = named.filter(script => script.type === 'module');
        if (modules.length === 1)
            return {src: modules[0].src};
        return {error: 'unsupported', detail: modules.length > 1 ? 'scheduler_module_duplicate'
            : named.length > 0 ? 'scheduler_module_classic' : 'scheduler_module_missing'};
    }

    // The client: the one function the module exports whose source has a
    // reviewed fingerprint (module.wrappers, comma-separated SHA-256 hex), under
    // whatever name the bundler gave it. Nothing in the module is called here.
    // The code the wrapper calls is not compared: a change there can leave an
    // outcome unknown, never a false success (zoom-refusal-diagnostics.md).
    async function schedulerClient(namespace, module, digest = sha256) {
        const refused = {error: 'unsupported', detail: 'provider_client'};
        const reviewed = typeof module?.wrappers === 'string' ? module.wrappers.split(',') : [];
        if (reviewed.length === 0 || !reviewed.every(value => /^[0-9a-f]{64}$/.test(value)))
            return refused;
        try {
            const found = new Set();
            for (const name of Object.keys(namespace ?? {})) {
                const value = namespace[name];
                if (typeof value === 'function' &&
                    reviewed.includes(await digest(normalizeSource(Function.prototype.toString.call(value)))))
                    found.add(value);
            }
            return found.size === 1 ? {K: [...found][0]} : refused;
        } catch (_) {
            return refused;
        }
    }

    // client.K is the scheduler's own request wrapper (Ie(url, json, whole,
    // blob) in Zoom's builds), found by schedulerClient. It preserves the
    // provider's own cookie/CSRF handling. Invoke it once; a lost response is
    // never retried.
    async function create(model, expected, request, client, fetcher = globalThis.fetch) {
        if (typeof expected?.issuer !== 'string' || !/^https:\/\/zoom\.us\/accounts\/[A-Za-z0-9_-]{1,128}$/.test(expected.issuer))
            return {error: 'identity_mismatch'};
        const prepared = await preflight(model, expected, request, fetcher);
        if (prepared.error)
            return prepared;
        let save;
        try {
            if (typeof client?.K !== 'function')
                return {error: 'unsupported', detail: 'provider_client'};
            save = client.K('/rest/meeting/save', true);
            if (typeof save !== 'function')
                return {error: 'unsupported', detail: 'provider_client'};
        } catch (_) {
            return {error: 'unsupported', detail: 'provider_client'};
        }
        try {
            const saved = createdResource(await save(prepared.payload), model, expected);
            if (saved.error)
                return saved;
            // The save reply is not proof of ownership: read the meeting back
            // by ID. C compares it with the request; absence is unknown.
            const readBack = await readBackCreated(model, saved.remoteId, fetcher);
            if (!readBack)
                return {error: 'unknown_outcome'};
            return {...saved, ownerSubject: readBack.host, readBack, recurring: readBack.recurring};
        } catch (_) {
            return {error: 'unknown_outcome'};
        }
    }

    async function readOwnedDraft(model, expected, resource, fetcher) {
        if (!schedulerMatches(model, expected) || typeof expected?.issuer !== 'string' ||
            !/^https:\/\/zoom\.us\/accounts\/[A-Za-z0-9_-]{1,128}$/.test(expected.issuer) ||
            resource?.ownerSubject !== expected.subject || resource.ownerIssuer !== expected.issuer ||
            typeof resource.remoteId !== 'string' || !/^[0-9]{9,11}$/.test(resource.remoteId))
            return {error: 'identity_mismatch'};
        if (resource.remoteId === String(model.pmi))
            return {error: 'unsupported'};
        try {
            const draft = await readJson(await fetcher('/rest/meeting/schedule?meetingNumber=' + resource.remoteId, {
                method: 'GET', credentials: 'same-origin', redirect: 'error', cache: 'no-store',
                headers: {'X-Requested-With': 'xmlhttprequest'},
            }));
            if (draft.errorCode === 201)
                return {error: 'auth_required'};
            if (draft.errorCode !== 0)
                return {error: 'remote_failure'};
            const meeting = draft.result?.meeting;
            if (!meeting || typeof meeting.scheduleFor?.value !== 'string')
                return {error: 'unsupported'};
            if (meeting.scheduleFor.value !== expected.subject)
                return {error: 'identity_mismatch'};
            const recurring = meeting.recurring?.value === true;
            if (meeting.meetingId?.value !== false || !meeting.recurring ||
                (!recurring && ![false, null].includes(meeting.recurring.value)) ||
                recurring !== (resource.recurring === true) ||
                (recurring && meeting.recurringType?.value !== 'CLASSIC'))
                return {error: 'unsupported'};
            return {draft, recurring};
        } catch (error) {
            return {error: error?.code === 'auth_required' ? 'auth_required' : 'remote_failure'};
        }
    }

    async function inspect(model, expected, resource, fetcher = globalThis.fetch) {
        const owned = await readOwnedDraft(model, expected, resource, fetcher);
        if (owned.error)
            return owned;
        // Ownership check only: keep the last confirmed participant URI until
        // a save returns a new canonical link. Never manufacture its pwd token.
        return {remoteId: resource.remoteId, joinUri: resource.joinUri,
            ownerSubject: expected.subject, ownerIssuer: expected.issuer, recurring: owned.recurring};
    }

    async function update(model, expected, request, resource, client, fetcher = globalThis.fetch) {
        const owned = await readOwnedDraft(model, expected, resource, fetcher);
        if (owned.error)
            return owned;
        let settings;
        try {
            settings = await readJson(await fetcher('/profile/setting_json?tab=zoomMailCalendar', {
                method: 'GET', credentials: 'same-origin', redirect: 'error', cache: 'no-store',
                headers: {'X-Requested-With': 'xmlhttprequest'},
            }));
        } catch (error) {
            return {error: error?.code === 'auth_required' ? 'auth_required' : 'remote_failure'};
        }
        const prepared = prepareCreate(owned.draft, model, expected, request, settings);
        if (prepared.error)
            return prepared;
        prepared.payload.frontParam = {responseToSingleOccurrence: false, groupId: '', sendEmailToRegistrants: false,
            targetUserId: null, meetingMasterEventId: ''};
        let save;
        try {
            save = client.K('/rest/meeting/save?meetingNumber=' + resource.remoteId, true);
            if (typeof save !== 'function') return {error: 'unsupported'};
        } catch (_) {
            return {error: 'unsupported'};
        }
        try {
            const saved = createdResource(await save(prepared.payload), model, expected);
            return !saved.error && saved.remoteId === resource.remoteId ? {...saved, recurring: request.recurring} : {error: 'unknown_outcome'};
        } catch (_) {
            return {error: 'unknown_outcome'};
        }
    }

    async function remove(model, expected, resource, client, fetcher = globalThis.fetch) {
        const owned = await readOwnedDraft(model, expected, resource, fetcher);
        if (owned.error)
            return owned;
        const policy = await calendarPolicyFromSession(fetcher);
        if (policy.error)
            return policy;
        let removeMeeting;
        try {
            removeMeeting = client.K('/meeting/delete', false, true);
            if (typeof removeMeeting !== 'function') return {error: 'unsupported'};
        } catch (_) {
            return {error: 'unsupported'};
        }
        try {
            const reply = await removeMeeting({id: resource.remoteId, sendMail: false, mailBody: ''});
            return reply?.status === true && (reply.errorCode === undefined || reply.errorCode === 0)
                ? {deleted: true} : {error: 'unknown_outcome'};
        } catch (_) {
            return {error: 'unknown_outcome'};
        }
    }

    return Object.freeze({identity, calendarPolicy, prepareCreate, preflight, calendarPolicyFromSession, normalizeSource,
        schedulerScript, schedulerClient, create, inspect, update, remove});
})()
