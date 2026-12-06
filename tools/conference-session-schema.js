// SPDX-License-Identifier: GPL-3.0-or-later
// Developer inspection only: emit types for known structural keys, never values
// or arbitrary property names (which can themselves contain private data).
globalThis.calendarInspectionSchema = function shape(value, depth = 0) {
    if (value === null)
        return {type: 'null'};
    if (typeof value !== 'object')
        return {type: typeof value};
    if (depth >= 8)
        return {type: 'object', truncated: true};
    if (Array.isArray(value))
        return {
            type: 'array',
            length: value.length,
            sample: value.length ? shape(value[0], depth + 1) : null,
        };
    const known = new Set([
        'status', 'result', 'data', 'errorCode', 'errorMessage', 'code', 'message',
        'userInfo', 'user', 'account', 'profile', 'organization', 'tenant', 'basic',
        'currUserId', 'isAdminView', 'fullName', 'firstName', 'lastName',
        'signIN', 'signInEmail', 'snsEmail',
        'userId', 'user_id', 'userUuid', 'uid', 'id', 'guid', 'hostId',
        'accountId', 'account_id', 'accountUuid', 'tenantId', 'organizationId',
        'email', 'displayEmail', 'name', 'displayName', 'userName',
        'isLoggedIn', 'enableSwitchUserLogin', 'maxAccounts', 'userType',
        'permissions', 'calendar', 'settings', 'syncEnabled',
        'value', 'enabled', 'locked', 'lock', 'featureId', 'featureOptions',
        'child', 'childParams', 'options', 'visible', 'supportLock',
        'meeting', 'userSetting', 'pmi', 'topic', 'startDate', 'startTime',
        'startTime2', 'duration', 'timezone', 'recurring', 'recurringType',
        'meetingId', 'scheduleFor', 'invitee', 'switcher', 'frontParam',
        'source', 'targetUserId', 'hourUnit', 'formDate',
    ]);
    const fields = {};
    let omittedKeys = 0;
    for (const key of Object.keys(value)) {
        if (known.has(key))
            fields[key] = shape(value[key], depth + 1);
        else
            omittedKeys++;
    }
    return {type: 'object', fields, omittedKeys};
};

// Read Zoom's literal server data without evaluating any page JavaScript.
// Skip comments/strings/regular expressions and reject repeated assignments.
globalThis.calendarInspectionData = function (scripts) {
    let result = null;
    for (const text of scripts) {
        if (typeof text !== 'string' || text.length > 256 * 1024)
            continue;
        let nesting = 0;
        for (let i = 0; i < text.length; i++) {
            const ch = text[i];
            if (ch === '"' || ch === "'" || ch === '`') {
                const quote = ch;
                while (++i < text.length) {
                    if (text[i] === '\\')
                        i++;
                    else if (text[i] === quote)
                        break;
                }
                continue;
            }
            if (ch === '/' && text[i + 1] === '/') {
                while (i < text.length && text[i] !== '\n')
                    i++;
                continue;
            }
            if (ch === '/' && text[i + 1] === '*') {
                const end = text.indexOf('*/', i + 2);
                i = end < 0 ? text.length : end + 1;
                continue;
            }
            if (ch === '/') {
                // Ambiguous division is deliberately unsupported, not executed.
                let inClass = false;
                while (++i < text.length) {
                    if (text[i] === '\\')
                        i++;
                    else if (text[i] === '[')
                        inClass = true;
                    else if (text[i] === ']')
                        inClass = false;
                    else if (text[i] === '/' && !inClass)
                        break;
                }
                continue;
            }
            if ('{[('.includes(ch))
                nesting++;
            else if ('}])'.includes(ch))
                nesting--;
            if (nesting !== 0 || ch !== 'w' || (i && /[\w.]/.test(text[i - 1])))
                continue;
            const prefix = /^window\.__data__(?:\.(basic|profile|signIN)|\[['"](basic|profile|signIN)['"]\])?\s*=\s*/.exec(text.slice(i));
            if (!prefix)
                continue;
            const member = prefix[1] || prefix[2] || null;
            if ((!member && result !== null) || (member && (result === null || Object.hasOwn(result, member))))
                return null;
            const start = i + prefix[0].length;
            if (text[start] !== '{')
                return null;
            let depth = 0;
            let quoted = false;
            let escaped = false;
            let end = -1;
            for (let j = start; j < text.length; j++) {
                const c = text[j];
                if (quoted) {
                    if (escaped)
                        escaped = false;
                    else if (c === '\\')
                        escaped = true;
                    else if (c === '"')
                        quoted = false;
                    continue;
                }
                if (c === '"')
                    quoted = true;
                else if (c === '{')
                    depth++;
                else if (c === '}' && --depth === 0) {
                    end = j;
                    break;
                }
            }
            if (end < 0)
                return null;
            try {
                const value = JSON.parse(text.slice(start, end + 1));
                if (member)
                    result[member] = value;
                else
                    result = value;
            } catch {
                return null;
            }
            i = end;
        }
    }
    return result;
};
