// Image attachments for vision models, which read PNG and JPEG. Other formats (WebP, GIF, ...) are re-encoded, and
// images wider or taller than `maxSide` pixels or larger than `maxBytes` are downscaled and recompressed.
export async function prepareImage(file, {maxSide = 2048, maxBytes = 2 * 1024 * 1024} = {}) {
    if (!Number.isFinite(maxSide) || maxSide < 1 || !Number.isFinite(maxBytes) || maxBytes < 1)
        throw new TypeError('maxSide and maxBytes must be positive finite numbers');
    const bitmap = await createImageBitmap(file);
    try {
        const scale = Math.min(1, maxSide / Math.max(bitmap.width, bitmap.height));
        const native = file.type === 'image/png' || file.type === 'image/jpeg';
        if (native && scale === 1 && file.size <= maxBytes) return file;
        const png = file.type === 'image/png';
        let width = Math.max(1, Math.floor(bitmap.width * scale));
        let height = Math.max(1, Math.floor(bitmap.height * scale));
        let quality = 0.9;
        for (;;) {
            const canvas = new OffscreenCanvas(width, height);
            canvas.getContext('2d').drawImage(bitmap, 0, 0, width, height);
            const blob = await canvas.convertToBlob(png ? {type: 'image/png'} : {type: 'image/jpeg', quality});
            if (blob.size <= maxBytes) return blob;
            if (!png && quality > 0.5) {
                quality = Math.max(0.5, quality - 0.1);
                continue;
            }
            if (width === 1 && height === 1)
                throw new Error(`Image cannot be encoded within the ${maxBytes}-byte limit`);
            width = Math.max(1, Math.floor(width * 0.8));
            height = Math.max(1, Math.floor(height * 0.8));
            quality = 0.9;
        }
    } finally {
        bitmap.close();
    }
}
