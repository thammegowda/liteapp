// A lazily expanded workspace file tree over fs.list, with optional per-path status badges (for example Git
// changes), and a grouped change list to pair with it.

function element(tag, className, text) {
    const node = document.createElement(tag);
    if (className) node.className = className;
    if (text !== undefined) node.textContent = text;
    return node;
}

let nextTreeGroupId = 0;

// A colored one-letter badge for a change status: modified, renamed, added, untracked or deleted.
export function statusBadge(status) {
    return element('span', `tree-badge ${status}`, status[0].toUpperCase());
}

export class FileTree {
    #call;
    #decorations = new Map();
    #element;
    #expanded = new Set(['']);
    #expansions = new Map();
    #focusedPath = null;
    #onOpen;
    #refreshId = 0;
    #selected = null;

    // call(method, payload): the service call function; element: the tree container; onOpen(path): a file was
    // clicked.
    constructor({call, element: container, onOpen}) {
        this.#call = call;
        this.#element = container;
        this.#onOpen = onOpen;
        container.setAttribute('role', 'tree');
    }

    async refresh() {
        const scroll = this.#element.scrollTop;
        const refreshId = ++this.#refreshId;
        const root = await this.#directory('', 0, () => this.#refreshId === refreshId);
        if (this.#refreshId !== refreshId) return;
        this.#element.replaceChildren(root);
        this.#updateTabStops();
        this.#element.scrollTop = scroll;
    }

    // Badges shown next to paths; a Map from path to status. Takes effect on the next refresh().
    setDecorations(decorations) {
        this.#decorations = decorations;
    }

    async #directory(path, depth, isCurrent) {
        const group = element('div', 'tree-group');
        group.setAttribute('role', 'group');
        try {
            const {entries} = await this.#call('fs.list', {path});
            if (!isCurrent()) return group;
            for (const entry of entries) {
                if (!isCurrent()) return group;
                group.append(...await this.#row(path, entry, depth, isCurrent));
            }
        } catch (error) {
            if (isCurrent()) group.append(element('div', 'tree-error', error.message));
        }
        return group;
    }

    async #row(parent, entry, depth, isCurrent) {
        const path = parent ? `${parent}/${entry.name}` : entry.name;
        const row = element('div', `tree-row ${entry.kind}`);
        row.style.paddingLeft = `${8 + depth * 14}px`;
        row.setAttribute('role', 'treeitem');
        row.tabIndex = -1;
        row.dataset.path = path;
        if (this.#selected === path) {
            row.classList.add('selected');
            row.setAttribute('aria-selected', 'true');
        }
        row.addEventListener('focus', () => {
            this.#focusedPath = path;
            this.#updateTabStops();
        });
        row.addEventListener('keydown', event => this.#keyDown(event, row, path, entry.kind));
        const directory = entry.kind === 'directory';
        const icon = element('span', 'tree-icon', directory ? (this.#expanded.has(path) ? '▾' : '▸') : '');
        row.append(icon, element('span', 'tree-name', entry.name));
        const status = this.#decorations.get(path);
        if (status) row.append(statusBadge(status));
        if (!directory) {
            if (entry.kind === 'file')
                row.addEventListener('click', () => this.#activateFile(row, path));
            return [row];
        }
        row.setAttribute('aria-expanded', `${this.#expanded.has(path)}`);
        const children = element('div', 'tree-children');
        children.id = `liteapp-tree-group-${++nextTreeGroupId}`;
        children.setAttribute('role', 'group');
        row.setAttribute('aria-owns', children.id);
        children.hidden = !this.#expanded.has(path);
        if (this.#expanded.has(path)) {
            const contents = await this.#directory(path, depth + 1, () => isCurrent() && this.#expanded.has(path));
            if (isCurrent() && this.#expanded.has(path)) children.append(contents);
            else {
                children.hidden = true;
                row.setAttribute('aria-expanded', 'false');
                icon.textContent = '▸';
            }
        }
        row.addEventListener('click', () => {
            row.focus();
            this.#toggleDirectory(row, children, icon, path);
        });
        return [row, children];
    }

    #visibleRows() {
        return [...this.#element.querySelectorAll('[role="treeitem"]')].filter(row => {
            for (let parent = row.parentElement; parent && parent !== this.#element; parent = parent.parentElement)
                if (parent.hidden) return false;
            return true;
        });
    }

    #updateTabStops() {
        const rows = this.#visibleRows();
        const activePath = rows.some(row => row.dataset.path === this.#focusedPath) ?
            this.#focusedPath : rows[0]?.dataset.path;
        for (const row of this.#element.querySelectorAll('[role="treeitem"]'))
            row.tabIndex = row.dataset.path === activePath ? 0 : -1;
    }

    #activateFile(row, path) {
        for (const selected of this.#element.querySelectorAll('.tree-row.selected')) {
            selected.classList.remove('selected');
            selected.removeAttribute('aria-selected');
        }
        row.classList.add('selected');
        row.setAttribute('aria-selected', 'true');
        this.#selected = path;
        this.#focusedPath = path;
        this.#updateTabStops();
        row.focus();
        this.#onOpen(path);
    }

    async #toggleDirectory(row, children, icon, path, focusFirst = false) {
        const token = (this.#expansions.get(path) ?? 0) + 1;
        this.#expansions.set(path, token);
        if (this.#expanded.has(path)) {
            this.#expanded.delete(path);
            children.replaceChildren();
            children.hidden = true;
            icon.textContent = '▸';
            row.setAttribute('aria-expanded', 'false');
            this.#updateTabStops();
            return;
        }
        this.#expanded.add(path);
        children.hidden = false;
        icon.textContent = '▾';
        row.setAttribute('aria-expanded', 'true');
        const refreshId = this.#refreshId;
        const contents = await this.#directory(path, path.split('/').length, () =>
            this.#refreshId === refreshId && this.#expansions.get(path) === token && this.#expanded.has(path));
        if (this.#refreshId !== refreshId || this.#expansions.get(path) !== token || !this.#expanded.has(path)) return;
        children.replaceChildren(contents);
        this.#updateTabStops();
        if (focusFirst) children.querySelector('[role="treeitem"]')?.focus();
    }

    #keyDown(event, row, path, kind) {
        const rows = this.#visibleRows();
        const index = rows.indexOf(row);
        let target;
        if (event.key === 'ArrowDown') target = rows[index + 1];
        else if (event.key === 'ArrowUp') target = rows[index - 1];
        else if (event.key === 'Home') target = rows[0];
        else if (event.key === 'End') target = rows.at(-1);
        else if (event.key === 'ArrowRight' && kind === 'directory') {
            event.preventDefault();
            const children = row.nextElementSibling;
            if (this.#expanded.has(path)) children.querySelector('[role="treeitem"]')?.focus();
            else this.#toggleDirectory(row, children, row.querySelector('.tree-icon'), path, true);
            return;
        } else if (event.key === 'ArrowLeft') {
            if (kind === 'directory' && this.#expanded.has(path)) {
                event.preventDefault();
                this.#toggleDirectory(row, row.nextElementSibling, row.querySelector('.tree-icon'), path);
                return;
            }
            const parentPath = path.includes('/') ? path.slice(0, path.lastIndexOf('/')) : '';
            target = rows.find(candidate => candidate.dataset.path === parentPath);
        } else if (event.key === 'Enter' || event.key === ' ') {
            event.preventDefault();
            if (kind === 'directory')
                this.#toggleDirectory(row, row.nextElementSibling, row.querySelector('.tree-icon'), path);
            else this.#activateFile(row, path);
            return;
        } else return;
        if (target) {
            event.preventDefault();
            target.focus();
        }
    }
}

// Renders groups of changed files: [{title, empty, items: [{path, status}], onOpen(item)}].
export function renderChanges(container, groups) {
    container.replaceChildren(...groups.map(group => {
        const section = element('div', 'change-group');
        section.append(element('h3', '', group.title));
        if (!group.items.length) section.append(element('p', 'empty', group.empty ?? 'No changes.'));
        for (const item of group.items) {
            const row = element('div', 'change-row');
            row.setAttribute('role', 'button');
            row.tabIndex = 0;
            row.append(statusBadge(item.status), element('span', 'change-path', item.path));
            row.title = `${item.status} — click to compare`;
            row.addEventListener('click', () => group.onOpen(item));
            row.addEventListener('keydown', event => {
                if (event.key !== 'Enter' && event.key !== ' ') return;
                event.preventDefault();
                group.onOpen(item);
            });
            section.append(row);
        }
        return section;
    }));
}
