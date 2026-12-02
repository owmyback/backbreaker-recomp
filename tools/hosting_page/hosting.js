// The "who's hosting" page: reads hosting.json, the file the session service writes
// (tools/session_service.py --list-file), and shows it. Everything in the list was typed by
// players or made by the service, so every value goes into the page as text, never as HTML.
'use strict';

const EVERY = 10 * 1000;       // between reads
const STALE = 60;              // seconds without a new list: the service may be down

function cell(row, text, cls) {
    const td = document.createElement('td');
    td.textContent = text;
    if (cls) td.className = cls;
    row.appendChild(td);
}

function spoken(code) {
    return /^[A-Z0-9]{6}$/.test(code) ? code.slice(0, 3) + '-' + code.slice(3) : '';
}

function show(list) {
    const status = document.getElementById('status'), table = document.getElementById('matches');
    const body = table.querySelector('tbody'), totals = document.getElementById('totals');
    const matches = Array.isArray(list.matches) ? list.matches.slice(0, 100) : [];
    const age = Math.floor(Date.now() / 1000) - Number(list.updated);
    body.replaceChildren();
    for (const m of matches) {
        const row = document.createElement('tr');
        cell(row, String(m.host).slice(0, 15));
        cell(row, m.ranked ? 'Ranked' : 'Player match');
        cell(row, Number(m.players) + ' of ' + Number(m.slots));
        cell(row, Number(m.minutes) < 1 ? 'under a minute' : Number(m.minutes) + ' min');
        cell(row, spoken(String(m.code)), 'code');
        body.appendChild(row);
    }
    table.hidden = matches.length === 0;
    status.className = '';
    if (!(age < STALE)) {
        status.className = 'stale';
        status.textContent = 'This list is ' + (age > 120 ? Math.floor(age / 60) + ' minutes' : 'over a minute') +
            ' old: the service may be down.';
    } else if (list.matchmaking === false) {
        status.textContent = 'Matchmaking is switched off for now: players meet by friend code only.';
    } else if (matches.length === 0) {
        status.textContent = 'Nobody is hosting a public match right now. Host one: someone may be looking.';
    } else {
        status.textContent = matches.length === 1 ? 'One match is open.' : matches.length + ' matches are open.';
    }
    totals.textContent = Number(list.online) + ' online, ' + Number(list.playing) + ' match(es) being played.';
}

async function read() {
    try {
        const answer = await fetch('hosting.json', { cache: 'no-store', credentials: 'omit' });
        if (!answer.ok) throw new Error(String(answer.status));
        show(await answer.json());
    } catch (e) {
        const status = document.getElementById('status');
        status.className = 'stale';
        status.textContent = 'The list could not be read.';
    }
}

read();
setInterval(read, EVERY);
