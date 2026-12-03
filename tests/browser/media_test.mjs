import assert from 'node:assert/strict';
import test from 'node:test';

import {resample} from '../../web/media/audio.mjs';
import {prepareImage} from '../../web/media/images.mjs';

test('resampling empty audio keeps it empty', () => {
    const samples = new Float32Array();
    assert.equal(resample(samples, 48000, 16000), samples);
});

test('image encoding respects byte limits and nonzero dimensions', async t => {
    const originalBitmap = globalThis.createImageBitmap;
    const originalCanvas = globalThis.OffscreenCanvas;
    t.after(() => {
        if (originalBitmap === undefined) delete globalThis.createImageBitmap;
        else globalThis.createImageBitmap = originalBitmap;
        if (originalCanvas === undefined) delete globalThis.OffscreenCanvas;
        else globalThis.OffscreenCanvas = originalCanvas;
    });

    let dimensions;
    globalThis.createImageBitmap = async () => ({width: 8192, height: 1, close() {}});
    globalThis.OffscreenCanvas = class {
        constructor(width, height) {
            dimensions = [width, height];
            this.width = width;
            this.height = height;
        }
        getContext() { return {drawImage() {}}; }
        async convertToBlob() { return {size: this.width * this.height * 10}; }
    };

    const blob = await prepareImage({type: 'image/png', size: 1000}, {maxSide: 2048, maxBytes: 10});
    assert.ok(blob.size <= 10);
    assert.ok(dimensions.every(dimension => dimension >= 1));
});

test('image encoding reports when the byte limit cannot be met', async t => {
    const originalBitmap = globalThis.createImageBitmap;
    const originalCanvas = globalThis.OffscreenCanvas;
    t.after(() => {
        if (originalBitmap === undefined) delete globalThis.createImageBitmap;
        else globalThis.createImageBitmap = originalBitmap;
        if (originalCanvas === undefined) delete globalThis.OffscreenCanvas;
        else globalThis.OffscreenCanvas = originalCanvas;
    });
    globalThis.createImageBitmap = async () => ({width: 1, height: 1, close() {}});
    globalThis.OffscreenCanvas = class {
        constructor(width, height) { this.width = width; this.height = height; }
        getContext() { return {drawImage() {}}; }
        async convertToBlob() { return {size: 2}; }
    };
    await assert.rejects(prepareImage({type: 'image/png', size: 100}, {maxBytes: 1}), /cannot be encoded/);
});
