// A long-lived application connection: request/event calls, session-wide broadcast events, heartbeats and automatic
// reconnection. By default it opens the desktop host's authenticated WebSocket; `open` can supply any transport
// (a Worker, an Android port). Transports without a `closed` promise can be used, but cannot be monitored for drops.
// After a drop it reopens the transport; the application then resynchronizes its state and calls subscribe() again.
import {RequestChannel} from '../transport/channel.mjs';
import {connectWebSocket} from '../transport/websocket-transport.mjs';

export class Connection {
    #channel = null;
    #heartbeat = null;
    #listeners = new Map();
    #options;

    // url: the desktop WebSocket; open(): returns a transport instead (url is then unused); heartbeat: a cheap
    // method called regularly so forwarders keep an idle socket open (null disables it); subscribeMethod: the
    // long-lived request that delivers broadcast events.
    constructor({
        url = `${location.protocol === 'https:' ? 'wss' : 'ws'}://${location.host}/ws`,
        open = () => connectWebSocket(url),
        heartbeat = {method: 'app.ping', intervalMs: 20000},
        subscribeMethod = 'events.subscribe',
    } = {}) {
        this.#options = {open, heartbeat, subscribeMethod};
    }

    // Opens the socket. onClosed runs when it drops; onReconnected after a later attempt succeeds.
    async connect({
        onClosed = () => {},
        onReconnected = async () => {},
        onError = error => console.error('Reconnection setup failed', error),
    } = {}) {
        const watch = (transport, channel) => {
            if (!transport.closed || typeof transport.closed.then !== 'function') return;
            transport.closed.then(async () => {
                if (this.#channel !== channel) return;
                this.#discard(channel);
                this.#channel = null;
                onClosed();
                for (let delay = 1000; ; delay = Math.min(delay * 2, 10000)) {
                    await new Promise(resolve => setTimeout(resolve, delay));
                    let opened;
                    try {
                        opened = await this.#open();
                    } catch {}
                    if (!opened) continue;
                    watch(opened.transport, opened.channel);
                    try {
                        await onReconnected();
                        return;
                    } catch (error) {
                        if (this.#channel === opened.channel) {
                            this.#discard(opened.channel);
                            this.#channel = null;
                        }
                        onError(error);
                        continue;
                    }
                }
            });
        };
        const opened = await this.#open();
        watch(opened.transport, opened.channel);
    }

    call(method, payload = {}, options = {}) {
        if (!this.#channel) return Promise.reject(new Error('not connected; reconnecting'));
        return this.#channel.request(method, payload, options);
    }

    // Starts receiving broadcast events; the server may replay an operation that is already in progress.
    subscribe() {
        this.call(this.#options.subscribeMethod, {}, {
            onEvent: event => {
                for (const listener of this.#listeners.get(event.type) ?? []) listener(event.payload);
            },
        }).catch(() => {});
    }

    on(type, listener) {
        if (!this.#listeners.has(type)) this.#listeners.set(type, []);
        this.#listeners.get(type).push(listener);
    }

    async #open() {
        const transport = await this.#options.open();
        let channel;
        try {
            channel = new RequestChannel(transport);
        } catch (error) {
            transport.close?.();
            throw error;
        }
        this.#channel = channel;
        const heartbeat = this.#options.heartbeat;
        clearInterval(this.#heartbeat);
        if (heartbeat)
            this.#heartbeat = setInterval(() => {
                if (this.#channel === channel) channel.request(heartbeat.method, {}).catch(() => {});
            },
                heartbeat.intervalMs);
        return {transport, channel};
    }

    #discard(channel) {
        clearInterval(this.#heartbeat);
        this.#heartbeat = null;
        channel.dispose('Connection closed');
    }
}
