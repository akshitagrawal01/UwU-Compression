export interface EncodeOptions {
  /** Keep every pixel exactly. Default: false (lossy). */
  lossless?: boolean;
  /** Lossy only. Lower is better and larger: about 5 (very good) to 30 (small). Default: 12. */
  quality?: number;
  /** 'realtime' is for lossy images only; with lossless it means 'fast'. */
  speed?: 'default' | 'fast' | 'realtime';
}

/** RGBA pixels (for example an ImageData object) to a .uwu file. */
export function encode(
  image: { width: number; height: number; data: Uint8Array | Uint8ClampedArray },
  options?: EncodeOptions,
): Promise<Uint8Array<ArrayBuffer>>;
