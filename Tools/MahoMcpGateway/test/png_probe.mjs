/// @file
/// @brief A ~100-line PNG decoder used by the acceptance tests (zero dependencies: `node:zlib` only).
///
/// The tests do not merely check the PNG magic: they decode the real pixel buffer and count how many
/// texels are lit, which is the only way to prove the capture pool rendered the TERRAIN instead of
/// handing back a cleared, black target. `stb_image_write` (what the engine uses) emits 8-bit RGB or
/// RGBA, non-interlaced, one `IDAT` (or a few) -- exactly the subset implemented here.

import zlib from 'node:zlib';

/** @brief Reads one big-endian uint32 from `buffer` at `offset`. */
function readU32(buffer, offset) {
  return buffer.readUInt32BE(offset);
}

/**
 * @brief Decodes a PNG into `{width, height, channels, pixels}` where `pixels` is tightly packed 8-bit.
 * @throws {Error} when the stream is not a PNG this decoder understands.
 */
export function decodePng(buffer) {
  if (buffer.length < 8 || buffer.readUInt32BE(0) !== 0x89504e47 || buffer.readUInt32BE(4) !== 0x0d0a1a0a) {
    throw new Error('not a PNG (bad signature)');
  }

  let cursor = 8;
  let width = 0;
  let height = 0;
  let bitDepth = 0;
  let colorType = 0;
  let interlace = 0;
  const idat = [];

  while (cursor + 8 <= buffer.length) {
    const length = readU32(buffer, cursor);
    const type = buffer.toString('ascii', cursor + 4, cursor + 8);
    const data = buffer.subarray(cursor + 8, cursor + 8 + length);
    cursor += 12 + length; // length + type + data + crc
    if (type === 'IHDR') {
      width = readU32(data, 0);
      height = readU32(data, 4);
      bitDepth = data[8];
      colorType = data[9];
      interlace = data[12];
    } else if (type === 'IDAT') {
      idat.push(data);
    } else if (type === 'IEND') {
      break;
    }
  }

  if (bitDepth !== 8) {
    throw new Error(`unsupported PNG bit depth ${bitDepth}`);
  }
  if (interlace !== 0) {
    throw new Error('interlaced PNG is not supported by this probe');
  }
  const channels = colorType === 6 ? 4 : colorType === 2 ? 3 : colorType === 0 ? 1 : colorType === 4 ? 2 : 0;
  if (channels === 0) {
    throw new Error(`unsupported PNG colour type ${colorType}`);
  }

  const inflated = zlib.inflateSync(Buffer.concat(idat));
  const stride = width * channels;
  const pixels = Buffer.alloc(stride * height);

  // Un-filter the scanlines (PNG filter types 0..4).
  for (let row = 0; row < height; row += 1) {
    const filter = inflated[row * (stride + 1)];
    const source = inflated.subarray(row * (stride + 1) + 1, row * (stride + 1) + 1 + stride);
    const out = pixels.subarray(row * stride, (row + 1) * stride);
    const previous = row > 0 ? pixels.subarray((row - 1) * stride, row * stride) : null;
    for (let index = 0; index < stride; index += 1) {
      const raw = source[index];
      const left = index >= channels ? out[index - channels] : 0;
      const up = previous ? previous[index] : 0;
      const upLeft = previous && index >= channels ? previous[index - channels] : 0;
      let value;
      switch (filter) {
        case 0: value = raw; break;
        case 1: value = raw + left; break;
        case 2: value = raw + up; break;
        case 3: value = raw + ((left + up) >> 1); break;
        case 4: {
          const p = left + up - upLeft;
          const pa = Math.abs(p - left);
          const pb = Math.abs(p - up);
          const pc = Math.abs(p - upLeft);
          const predictor = pa <= pb && pa <= pc ? left : pb <= pc ? up : upLeft;
          value = raw + predictor;
          break;
        }
        default: throw new Error(`bad PNG filter ${filter}`);
      }
      out[index] = value & 0xff;
    }
  }

  return { width, height, channels, pixels };
}

/** @brief Counts texels whose RGB is above `threshold` (the "the picture is not black" census). */
export function countLitPixels(image, threshold = 8) {
  const { width, height, channels, pixels } = image;
  let lit = 0;
  for (let index = 0; index < width * height; index += 1) {
    const base = index * channels;
    if (pixels[base] > threshold || pixels[base + 1] > threshold || pixels[base + 2] > threshold) {
      lit += 1;
    }
  }
  return lit;
}

/** @brief A 64-bit FNV-1a hash of the decoded pixels (a fingerprint of one rendered viewpoint). */
export function hashPixels(image) {
  let hash = 1469598103934665603n;
  const { pixels } = image;
  for (let index = 0; index < pixels.length; index += 1) {
    hash ^= BigInt(pixels[index]);
    hash = (hash * 1099511628211n) & 0xffffffffffffffffn;
  }
  return hash.toString(16).padStart(16, '0');
}

export default decodePng;