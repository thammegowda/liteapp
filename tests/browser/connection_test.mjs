import assert from 'node:assert/strict';
import test from 'node:test';

import {Connection} from '../../web/host/connection.mjs';

class MockTransport {
    #listeners = new Set();
    #finishClosed;

    constructor({observeClose = true, respond = true} = {}) {
        this.respond = respond;
        if (observeClose) this.closed = new Promise(resolve => { this.#finishClosed = resolve; });
    }

    post(message) {
        if (!this.respond) return;
        queueMicrotask(() => {
            for (const listener of this.#listeners)
                listener({version: 1, kind: 'event', id: message.id, sequence: 0, type: 'completed', payload: {}});
        });
    }

    subscribe(listener) {
        this.#listeners.add(listener);
        return () => this.#listeners.delete(listener);
    }

    close() {
        this.#finishClosed?.();
    }

    disconnect() {
        this.#finishClosed?.();
    }
}

test('supports transports without a closed promise', async () => {
    const connection = new Connection({
        url: 'ws://example.test/ws',
        open: async () => new MockTransport({observeClose: false}),
        heartbeat: null,
    });
    await connection.connect();
    assert.deepEqual(await connection.call('ping'), {});
});

test('disposes pending requests when the transport closes', async () => {
    const transport = new MockTransport({respond: false});
    let opens = 0;
    const connection = new Connection({
        url: 'ws://example.test/ws',
        open: async () => ++opens === 1 ? transport : new MockTransport({observeClose: false}),
        heartbeat: null,
    });
    let closed;
    const didClose = new Promise(resolve => { closed = resolve; });
    await connection.connect({onClosed: closed});
    const request = connection.call('pending');
    transport.disconnect();
    await didClose;
    await assert.rejects(request, /Connection closed/);
    await assert.rejects(connection.call('after-close'), /not connected/);
});

test('retries when reconnection state restoration fails', async () => {
    let opens = 0;
    let attempts = 0;
    let initial;
    let resolveClosed;
    let resolveRestored;
    const closed = new Promise(resolve => { resolveClosed = resolve; });
    const restored = new Promise(resolve => { resolveRestored = resolve; });
    const connection = new Connection({
        url: 'ws://example.test/ws',
        open: async () => {
            opens++;
            const transport = new MockTransport({observeClose: opens < 3});
            if (opens === 1) initial = transport;
            return transport;
        },
        heartbeat: null,
    });
    const originalSetTimeout = globalThis.setTimeout;
    globalThis.setTimeout = callback => {
        queueMicrotask(callback);
        return 0;
    };
    try {
        await connection.connect({
            onClosed: resolveClosed,
            onReconnected: async () => {
                if (++attempts === 1) throw new Error('resynchronization failed');
                resolveRestored();
            },
            onError() {},
        });
        initial.disconnect();
        await closed;
        await restored;
        assert.equal(opens, 3);
        assert.equal(attempts, 2);
        assert.deepEqual(await connection.call('ping'), {});
    } finally {
        globalThis.setTimeout = originalSetTimeout;
    }
});
