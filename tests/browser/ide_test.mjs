import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import test from 'node:test';

import {FileTree, renderChanges} from '../../web/ide/file-tree.mjs';
import {enableSplitters} from '../../web/ide/splitters.mjs';

class MockElement {
    attributes = new Map();
    children = [];
    dataset = {};
    hidden = false;
    listeners = new Map();
    parentElement = null;
    scrollTop = 0;
    style = {setProperty: (name, value) => { this.style[name] = value; }};
    tabIndex = 0;
    _className = '';
    _text = '';

    constructor(tagName = 'div') {
        this.tagName = tagName.toUpperCase();
        this.classList = {
            add: (...names) => {
                const classes = new Set(this._className.split(/\s+/).filter(Boolean));
                names.forEach(name => classes.add(name));
                this._className = [...classes].join(' ');
            },
            remove: (...names) => {
                const classes = new Set(this._className.split(/\s+/).filter(Boolean));
                names.forEach(name => classes.delete(name));
                this._className = [...classes].join(' ');
            },
            contains: name => this._className.split(/\s+/).includes(name),
        };
    }

    set className(value) { this._className = value; }
    get className() { return this._className; }
    set textContent(value) {
        this.replaceChildren();
        this._text = String(value);
    }
    get textContent() { return this._text + this.children.map(child => child.textContent).join(''); }
    get nextElementSibling() {
        const siblings = this.parentElement?.children ?? [];
        return siblings[siblings.indexOf(this) + 1] ?? null;
    }
    get isConnected() { return Boolean(this.parentElement); }

    setAttribute(name, value) { this.attributes.set(name, String(value)); }
    getAttribute(name) { return this.attributes.get(name) ?? null; }
    removeAttribute(name) { this.attributes.delete(name); }
    addEventListener(type, listener) {
        const listeners = this.listeners.get(type) ?? [];
        listeners.push(listener);
        this.listeners.set(type, listeners);
    }
    removeEventListener(type, listener) {
        this.listeners.set(type, (this.listeners.get(type) ?? []).filter(entry => entry !== listener));
    }
    dispatch(type, properties = {}) {
        let prevented = false;
        const event = {
            type, target: this, currentTarget: this, ...properties,
            preventDefault() { prevented = true; },
            stopPropagation() {},
            get defaultPrevented() { return prevented; },
        };
        for (const listener of [...(this.listeners.get(type) ?? [])]) listener(event);
        return event;
    }
    focus() {
        globalThis.document.activeElement = this;
        this.dispatch('focus');
    }
    append(...items) {
        for (const item of items) {
            if (typeof item === 'string') continue;
            item.parentElement?.removeChild(item);
            item.parentElement = this;
            this.children.push(item);
        }
    }
    replaceChildren(...items) {
        for (const child of this.children) child.parentElement = null;
        this.children = [];
        this._text = '';
        this.append(...items);
    }
    removeChild(child) {
        this.children.splice(this.children.indexOf(child), 1);
        child.parentElement = null;
    }
    remove() { this.parentElement?.removeChild(this); }
    setPointerCapture(pointerId) { this.pointerIdCaptured = pointerId; }
    querySelectorAll(selector) {
        const matches = element => {
            if (selector.startsWith('[role=')) {
                const role = selector.match(/role=["']([^"']+)/)?.[1];
                return element.getAttribute('role') === role;
            }
            if (selector.startsWith('[data-tab-id=')) {
                const id = selector.match(/data-tab-id=["']([^"']+)/)?.[1];
                return element.dataset.tabId === id;
            }
            return selector.split('.').filter(Boolean).every(name => element.classList.contains(name));
        };
        const result = [];
        const visit = element => {
            for (const child of element.children) {
                if (matches(child)) result.push(child);
                visit(child);
            }
        };
        visit(this);
        return result;
    }
    querySelector(selector) { return this.querySelectorAll(selector)[0] ?? null; }
}

globalThis.document = {
    activeElement: null,
    documentElement: {style: {setProperty(name, value) { this[name] = value; }}},
    createElement: tagName => new MockElement(tagName),
};
globalThis.innerWidth = 1000;
globalThis.innerHeight = 800;

const deferred = () => {
    let resolve, reject;
    const promise = new Promise((res, rej) => { resolve = res; reject = rej; });
    return {promise, resolve, reject};
};

test('file tree supports keyboard movement and activation', async () => {
    const treeElement = new MockElement();
    const opened = [];
    const tree = new FileTree({
        element: treeElement,
        call: async (_method, {path}) => ({entries: path ? [{name: 'nested.js', kind: 'file'}] : [
            {name: 'src', kind: 'directory'}, {name: 'readme.md', kind: 'file'},
        ]}),
        onOpen: path => opened.push(path),
    });
    await tree.refresh();
    const [directory, file] = treeElement.querySelectorAll('[role="treeitem"]');
    assert.equal(directory.getAttribute('aria-expanded'), 'false');
    assert.equal(directory.getAttribute('aria-owns'), directory.nextElementSibling.id);
    assert.equal(directory.tabIndex, 0);

    directory.dispatch('keydown', {key: 'ArrowDown'});
    assert.equal(document.activeElement, file);
    file.dispatch('keydown', {key: 'Enter'});
    assert.deepEqual(opened, ['readme.md']);
    assert.equal(file.getAttribute('aria-selected'), 'true');
});

test('collapsing a tree directory discards its pending expansion response', async () => {
    const treeElement = new MockElement();
    const listing = deferred();
    const tree = new FileTree({
        element: treeElement,
        call: (_method, {path}) => path ? listing.promise : Promise.resolve({
            entries: [{name: 'src', kind: 'directory'}],
        }),
        onOpen() {},
    });
    await tree.refresh();
    const directory = treeElement.querySelector('[role="treeitem"]');
    directory.dispatch('keydown', {key: 'ArrowRight'});
    assert.equal(directory.getAttribute('aria-expanded'), 'true');
    directory.dispatch('keydown', {key: 'ArrowLeft'});
    assert.equal(directory.getAttribute('aria-expanded'), 'false');

    listing.resolve({entries: [{name: 'stale.js', kind: 'file'}]});
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(directory.nextElementSibling.hidden, true);
    assert.equal(directory.nextElementSibling.querySelector('[role="treeitem"]'), null);
});

test('changed-file rows activate with Enter and Space', () => {
    const container = new MockElement();
    const opened = [];
    const item = {path: 'src/app.js', status: 'modified'};
    renderChanges(container, [{title: 'Working tree', items: [item], onOpen: value => opened.push(value)}]);
    const row = container.querySelector('.change-row');
    assert.equal(row.getAttribute('role'), 'button');
    assert.equal(row.tabIndex, 0);
    row.dispatch('keydown', {key: 'Enter'});
    row.dispatch('keydown', {key: ' '});
    assert.deepEqual(opened, [item, item]);
});

test('splitters clean up pointer handlers on cancel and lost capture', () => {
    const splitter = new MockElement();
    splitter.dataset = {resize: '--sidebar', edge: 'left'};
    const root = {querySelectorAll: () => [splitter]};
    const styles = document.documentElement.style;
    enableSplitters(root);
    for (const cleanupEvent of ['pointercancel', 'lostpointercapture']) {
        delete styles['--sidebar'];
        splitter.dispatch('pointerdown', {pointerId: 7, preventDefault() {}});
        splitter.dispatch('pointermove', {pointerId: 8, clientX: 300, clientY: 0});
        assert.equal(styles['--sidebar'], undefined);
        splitter.dispatch('pointermove', {pointerId: 7, clientX: 300, clientY: 0});
        assert.equal(styles['--sidebar'], '300px');
        splitter.dispatch(cleanupEvent, {pointerId: 7});
        splitter.dispatch('pointermove', {pointerId: 7, clientX: 500, clientY: 0});
        assert.equal(styles['--sidebar'], '300px');
    }
});

function fakeCodeMirror() {
    class Compartment {
        of(value) { return value; }
        reconfigure(value) { return value; }
    }
    class EditorView {
        static updateListener = {of: () => []};
        static theme = () => [];
        constructor({parent, state}) {
            this.parent = parent;
            this.state = state;
            EditorView.instances.push(this);
        }
        focus() {}
        destroy() {}
        dispatch({changes}) {
            this.state.doc = new FakeText(this.state.doc.toString().slice(0, changes.from) +
                changes.insert + this.state.doc.toString().slice(changes.to));
        }
    }
    EditorView.instances = [];
    class FakeText {
        constructor(value) { this.value = value; this.length = value.length; }
        toString() { return this.value; }
    }
    const EditorState = {
        create: ({doc}) => ({doc: new FakeText(doc)}),
        allowMultipleSelections: {of: () => []},
        readOnly: {of: () => []},
    };
    const arrays = new Set([
        'closeBracketsKeymap', 'defaultKeymap', 'searchKeymap', 'historyKeymap', 'foldKeymap', 'completionKeymap',
    ]);
    const api = new Proxy({
        Compartment, EditorView, EditorState, oneDark: [], defaultHighlightStyle: [],
        StreamLanguage: {define: () => []}, keymap: {of: () => []},
    }, {
        get(target, name) {
            if (name in target) return target[name];
            if (arrays.has(name)) return [];
            return (...args) => [];
        },
    });
    return {api, EditorView};
}

test('editor tabs are focusable and reload preserves edits made during the read', async () => {
    let read = null;
    const {api, EditorView} = fakeCodeMirror();
    const source = (await readFile(new URL('../../web/ide/editor.mjs', import.meta.url), 'utf8'))
        .replace("import * as cm from '../libs/codemirror/codemirror.mjs';", '')
        .replace('export class Editor', 'class Editor');
    const Editor = new Function('cm', 'document', 'addEventListener', `\n${source}\nreturn Editor;`)(
        api, document, () => {},
    );
    const tabs = new MockElement(), area = new MockElement();
    const editor = new Editor({
        call: async (method, {path}) => {
            if (method !== 'fs.read') throw new Error(`Unexpected call: ${method}`);
            if (path === 'first.js' && read) {
                const current = read;
                read = null;
                return current.promise;
            }
            return {content: 'initial', modified_ns: 1};
        },
        tabs, area, theme: {dark: false, onChange() {}},
    });
    await editor.openFile('first.js');
    await editor.openFile('second.js');
    const activeTab = tabs.children[1].querySelector('[role="tab"]');
    assert.equal(activeTab.getAttribute('role'), 'tab');
    assert.equal(activeTab.tabIndex, 0);
    assert.equal(activeTab.getAttribute('aria-controls'), 'editor-panel-editor-tab-2');
    activeTab.dispatch('keydown', {key: 'ArrowLeft'});
    assert.equal(tabs.children[0].querySelector('[role="tab"]').getAttribute('aria-selected'), 'true');
    assert.equal(document.activeElement, tabs.children[0].querySelector('[role="tab"]'));

    const reload = deferred();
    read = reload;
    editor.filesChanged(['first.js']);
    const view = EditorView.instances[0];
    view.dispatch({changes: {from: 0, to: view.state.doc.length, insert: 'typed while reading'}});
    reload.resolve({content: 'changed on disk', modified_ns: 2});
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(view.state.doc.toString(), 'typed while reading');
});

test('editor previews raster images via fs.read_binary and toggles SVG preview/source', async () => {
    const {api} = fakeCodeMirror();
    const source = (await readFile(new URL('../../web/ide/editor.mjs', import.meta.url), 'utf8'))
        .replace("import * as cm from '../libs/codemirror/codemirror.mjs';", '')
        .replace('export class Editor', 'class Editor');
    const Editor = new Function('cm', 'document', 'addEventListener', `\n${source}\nreturn Editor;`)(
        api, document, () => {},
    );
    let pngBase64 = 'iVBORw0KGgo=';
    const tabs = new MockElement(), area = new MockElement();
    const editor = new Editor({
        call: async (method, {path}) => {
            if (method === 'fs.read_binary' && path === 'shot.png')
                return {path, content_base64: pngBase64, size: 8};
            if (method === 'fs.read' && path === 'icon.svg')
                return {path, content: '<svg xmlns="http://www.w3.org/2000/svg"></svg>', modified_ns: '1'};
            throw new Error(`Unexpected call: ${method} ${path}`);
        },
        tabs, area, theme: {dark: false, onChange() {}},
    });
    await editor.openFile('shot.png');
    const pngImg = area.children[0].querySelector('.media-image');
    assert.ok(pngImg, 'expected an <img> element for shot.png');
    assert.equal(pngImg.src, 'data:image/png;base64,iVBORw0KGgo=');
    // Live reload updates the image source when the file changes on disk.
    pngBase64 = 'AAAA';
    editor.filesChanged(['shot.png']);
    await new Promise(resolve => setImmediate(resolve));
    assert.equal(pngImg.src, 'data:image/png;base64,AAAA');

    await editor.openFile('icon.svg');
    const svgPane = area.children[1];
    const svgImg = svgPane.querySelector('.media-image');
    assert.ok(svgImg, 'expected an <img> element for icon.svg');
    assert.ok(svgImg.src.startsWith('data:image/svg+xml;base64,'));
    const modeButton = svgPane.querySelector('.pane-header').children.find(child => child.textContent === 'Source');
    assert.ok(modeButton, 'expected Source toggle button for SVG');
    modeButton.dispatch('click');
    assert.equal(modeButton.textContent, 'Preview');
});

test('terminal retries failed opens without allowing stale failures to clear the current session', async () => {
    const source = (await readFile(new URL('../../web/ide/terminal.mjs', import.meta.url), 'utf8'))
        .replace("import {Terminal} from '../libs/xterm/xterm.mjs';", '')
        .replace("import {FitAddon} from '../libs/xterm/addon-fit.mjs';", '')
        .replace('export class TerminalPanel', 'class TerminalPanel');
    class Terminal {
        static instances = [];
        cols = 80;
        rows = 24;
        options = {};
        dataListener = null;
        resizeListener = null;
        constructor() {
            this.buffer = '';
            Terminal.instances.push(this);
        }
        loadAddon() {}
        open() {}
        onData(listener) { this.dataListener = listener; }
        onResize(listener) { this.resizeListener = listener; }
        write(text) { this.buffer += text; }
        focus() {}
        reset() {}
    }
    class FitAddon { fit() {} }
    const Panel = new Function(
        'Terminal', 'FitAddon', 'document', 'getComputedStyle', 'ResizeObserver', 'requestAnimationFrame',
        'atob', `\n${source}\nreturn TerminalPanel;`,
    )(Terminal, FitAddon, document, () => ({getPropertyValue: () => ''}), class { observe() {} },
        callback => callback(), value => value);
    const first = deferred();
    let attempts = 0;
    const panel = new MockElement();
    panel.hidden = true;
    const terminal = new Panel({
        call: () => {
            attempts++;
            return attempts === 1 ? first.promise : new Promise(() => {});
        },
        panel, host: new MockElement(), theme: {onChange() {}},
    });
    terminal.toggle(true);
    first.reject(new Error('opening failed'));
    await new Promise(resolve => setImmediate(resolve));
    terminal.toggle(true);
    assert.equal(attempts, 2);

    const staleOpen = deferred(), currentOpen = deferred();
    const stalePanel = new MockElement();
    stalePanel.hidden = true;
    let request = 0;
    const restarted = new Panel({
        call: () => [staleOpen, currentOpen][request++].promise,
        panel: stalePanel, host: new MockElement(), theme: {onChange() {}},
    });
    restarted.toggle(true);
    restarted.restart();
    staleOpen.reject(new Error('cancelled old open'));
    await new Promise(resolve => setImmediate(resolve));
    restarted.toggle(true);
    assert.equal(request, 2);

    const sent = [];
    const replies = [];
    const orderedPanel = new MockElement();
    orderedPanel.hidden = true;
    const ordered = new Panel({
        call: (method, payload, options) => {
            if (method === 'terminal.open') {
                options.onEvent({type: 'opened', payload: {id: 100 + sent.length}});
                return new Promise(() => {});
            }
            sent.push(payload);
            const reply = deferred();
            replies.push(reply);
            return reply.promise;
        },
        panel: orderedPanel, host: new MockElement(), theme: {onChange() {}},
    });
    ordered.toggle(true);
    const emulator = Terminal.instances.at(-1);
    emulator.dataListener('old-first');
    emulator.dataListener('old-second');
    await new Promise(resolve => setImmediate(resolve));
    assert.deepEqual(sent.map(({data}) => data), ['old-first']);
    ordered.restart();
    emulator.dataListener('new-session');
    await new Promise(resolve => setImmediate(resolve));
    assert.deepEqual(sent.map(({data}) => data), ['old-first', 'new-session']);
    replies[0].resolve({});
    await new Promise(resolve => setImmediate(resolve));
    assert.deepEqual(sent.map(({data}) => data), ['old-first', 'new-session']);
});
