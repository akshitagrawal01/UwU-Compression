export interface DecodeOptions {
  /** Refuse larger images before memory is allocated. Default: 64 million pixels, or the limit of the codec if trusted. */
  maxPixels?: number;
  /** Set to true for files you made yourself: also accepts tiny files that describe a huge flat image. */
  trusted?: boolean;
}

export interface DecodedImage {
  type: 'image';
  width: number;
  height: number;
  /** RGBA, 4 bytes per pixel, alpha not premultiplied. Fits `new ImageData(data, width, height)`. */
  data: Uint8ClampedArray<ArrayBuffer>;
  /** 1 for a still picture. */
  frameCount: number;
  /** 0 = repeat for ever. */
  loopCount: number;
  /** Milliseconds this frame is shown; 0 for a still picture. */
  duration: number;
}

export interface DecodedJpeg {
  type: 'jpeg';
  /** The original .jpg file, byte for byte. */
  data: Uint8Array<ArrayBuffer>;
}

export type BinaryInput = ArrayBuffer | ArrayBufferView;

export function configure(options: { wasmUrl?: string | URL; wasmBinary?: ArrayBuffer | Uint8Array }): void;
export function isUwu(data: BinaryInput): boolean;
export function getChunk(data: BinaryInput, name: 'iccp' | 'exif' | 'xmp ' | string): Promise<Uint8Array<ArrayBuffer> | null>;
export function decode(data: BinaryInput, options?: DecodeOptions): Promise<DecodedImage | DecodedJpeg>;
export function decodeFrames(data: BinaryInput, options?: DecodeOptions): AsyncGenerator<DecodedImage, void>;
export function decodeToBlob(data: BinaryInput, options?: DecodeOptions): Promise<Blob>;
