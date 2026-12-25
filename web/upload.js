// SPDX-License-Identifier: MIT
'use strict';

/*
 * <iap-upload api="/api/iap">: the firmware upload, for any page the device serves. Light DOM: it
 * takes the page's style sheet, and works without one.
 * Labels are English for the browser to translate; device values are inserted as text only.
 *
 * After a result it dispatches a bubbling 'refresh' event: the values of <api> have changed.
 * Logins are the application's: a 401 is shown, and told to the page by a bubbling 'unauthorized' event.
 *
 * Checks before sending: an update starts only when none runs (the device refuses one during
 * another and closes the connection, so the browser would only see it reset), the file must fit
 * the partition and start like an ESP image, and it must not be the running build (same ELF
 * SHA). The device judges the rest.
 */

const STATUS_TIMEOUT_MS = 10000;
const BACK_POLL_MS = 2000;
const BACK_LIMIT_MS = 90000;
/* A guess for the countdown while the device reboots: measured about 8 s on the home network,
   about 14 s on the setup AP (the client has to join it again). Past it the text has no number. */
const REBOOT_GUESS_S = 10;
const IMAGE_MAGIC = 0xE9;
/* The app description's ELF SHA-256 in an image: after the image header (24 bytes), the first
   segment header (8) and 144 bytes of the description. The device reports its first 4 bytes. */
const SHA_AT = 176;

class LoginNeeded extends Error {
    constructor() {
        super('Login required. Log in, then reload this page.');
    }
}

async function request(method, url) {
    const ctl = new AbortController();
    const timer = setTimeout(() => ctl.abort(), STATUS_TIMEOUT_MS);
    try {
        const r = await fetch(url, { method, cache: 'no-store', signal: ctl.signal });
        if (r.status === 401) {
            throw new LoginNeeded();
        }
        const j = await r.json().catch(() => null);
        if (!r.ok) {
            throw new Error((j && j.error) || r.status + ' ' + r.statusText);
        }
        return j;
    } finally {
        clearTimeout(timer);
    }
}

const sleep = ms => new Promise(ok => setTimeout(ok, ms));
const kb = n => Math.ceil(n / 1024) + ' KB';

class IapUpload extends HTMLElement {
    connectedCallback() {
        if (this.file) {
            return;
        }
        const id = 'iap-file-' + Math.random().toString(36).slice(2);
        this.file = Object.assign(document.createElement('input'), { type: 'file', id, accept: '.bin,application/octet-stream' });
        const label = Object.assign(document.createElement('label'), { htmlFor: id, textContent: 'Firmware file (.bin)' });
        const field = document.createElement('div');
        field.className = 'field';
        field.append(label, this.file);
        this.send = Object.assign(document.createElement('button'), { type: 'button', className: 'btn-save', textContent: 'Upload' });
        this.msg = document.createElement('p');
        this.msg.style.marginTop = 'var(--gap)';
        this.msg.setAttribute('role', 'status');
        this.msg.setAttribute('aria-live', 'polite');
        this.applyBtn = Object.assign(document.createElement('button'), { type: 'button', className: 'btn-secondary', textContent: 'Apply now (reboot)', hidden: true });
        this.applyBtn.style.marginTop = 'var(--gap)';
        this.append(field, this.send, this.msg, this.applyBtn);
        this.send.addEventListener('click', () => this.upload().catch(e => this.fail(e)));
        this.applyBtn.addEventListener('click', () => this.apply().catch(e => this.fail(e)));
        this.probe().then(st => this.offerApply(st)).catch(e => this.fail(e));
    }

    get api() {
        return this.getAttribute('api') || '/api/iap';
    }

    say(text) {
        this.msg.textContent = text;
    }

    fail(e) {
        this.say(e.name === 'AbortError' ? 'Device not reachable.' : e.message);
        this.busy(false);
        if (e instanceof LoginNeeded) {
            this.dispatchEvent(new Event('unauthorized', { bubbles: true }));
        }
    }

    busy(on) {
        this.send.disabled = on;
        this.file.disabled = on;
        this.applyBtn.disabled = on;
    }

    status() {
        return request('GET', this.api);
    }

    /* The same, null when there is no usable answer: only a missing login is an error. */
    probe() {
        return this.status().catch(e => {
            if (e instanceof LoginNeeded) {
                throw e;
            }
            return null;
        });
    }

    changed() {
        this.dispatchEvent(new Event('refresh', { bubbles: true }));
    }

    /* Only for a product that does not reboot by itself: otherwise the device is already on its way. */
    offerApply(st) {
        this.applyBtn.hidden = !(st && st.pending && !st.reboot && st.state === 'idle');
    }

    async upload() {
        const f = this.file.files[0];
        if (!f) {
            this.say('Choose a firmware file first.');
            return;
        }
        this.busy(true);
        this.applyBtn.hidden = true;
        const st = await this.status();
        if (st.state !== 'idle') {
            this.busy(false);
            this.say('Another update is running: try again when it ends.');
            return;
        }
        if (f.size > st.max) {
            this.busy(false);
            this.say('File too large: ' + kb(f.size) + ', the device takes at most ' + kb(st.max) + '.');
            return;
        }
        const head = new Uint8Array(await f.slice(0, SHA_AT + 4).arrayBuffer());
        if (head[0] !== IMAGE_MAGIC) {
            this.busy(false);
            this.say('Not a firmware image: choose the .bin file of the build.');
            return;
        }
        const sha = [...head.slice(SHA_AT)].map(b => b.toString(16).padStart(2, '0')).join('');
        if (sha === st.sha) {
            this.busy(false);
            this.say('This is the firmware the device runs: choose another build.');
            return;
        }
        this.say('Uploading… 0 %');
        const r = await this.post(f);
        if (r.status === 401) {
            throw new LoginNeeded();
        }
        if (r.status === 0) {
            /* Connection lost, or refused while sending: ask the device which. */
            const now = await this.probe();
            this.busy(false);
            this.say(now && now.state !== 'idle' ? 'Another update is running: try again when it ends.'
                                                 : 'Upload failed: the connection was lost.');
            return;
        }
        const j = r.json || {};
        this.changed();
        if (!j.ok) {
            this.busy(false);
            this.say('Refused: ' + (j.error || r.status));
            return;
        }
        if (j.reboot) {
            await this.waitBack(st.running, 'Installed. Rebooting into it');
            return;
        }
        this.busy(false);
        this.say('Installed. It runs after a reboot.');
        this.offerApply(await this.status());
    }

    post(f) {
        return new Promise(done => {
            const x = new XMLHttpRequest();
            x.open('POST', this.api + '/upload');
            x.setRequestHeader('Content-Type', 'application/octet-stream');
            x.upload.onprogress = e => {
                if (e.lengthComputable) {
                    const p = Math.floor(e.loaded * 100 / e.total);
                    this.say(p < 100 ? 'Uploading… ' + p + ' %' : 'Checking and installing…');
                }
            };
            x.onload = () => {
                let json = null;
                try {
                    json = JSON.parse(x.responseText);
                } catch (e) {
                    /* Not JSON: an error page of the server. */
                }
                done({ status: x.status, json });
            };
            x.onerror = () => done({ status: 0, json: null });
            x.send(f);
        });
    }

    async apply() {
        this.busy(true);
        try {
            const st = await this.status();
            await request('POST', this.api + '/apply');
            this.applyBtn.textContent = 'Rebooting…';
            await this.waitBack(st.running, 'Rebooting into the update');
        } finally {
            this.applyBtn.textContent = 'Apply now (reboot)';
        }
    }

    /* Back when it answers from the other partition with nothing pending: the new firmware runs. */
    async waitBack(before, text) {
        const start = Date.now();
        const tell = () => {
            const left = REBOOT_GUESS_S - Math.floor((Date.now() - start) / 1000);
            this.say(text + '… ' + (left > 0 ? 'about ' + left + ' s' : 'almost back'));
        };
        tell();
        const ticker = setInterval(tell, 1000);
        try {
            while (Date.now() - start < BACK_LIMIT_MS) {
                await sleep(BACK_POLL_MS);
                const st = await this.probe();
                if (st && st.running !== before && !st.pending) {
                    this.busy(false);
                    this.applyBtn.hidden = true;
                    this.say('Running version ' + st.version + ' from ' + st.running + '.');
                    this.changed();
                    return;
                }
            }
        } finally {
            clearInterval(ticker);
        }
        this.busy(false);
        this.say('The device did not come back within ' + BACK_LIMIT_MS / 1000 + ' s: reload the page.');
    }
}

customElements.define('iap-upload', IapUpload);
