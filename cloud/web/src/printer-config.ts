import type { PrinterConfigPayload } from '../../functions/src/contract.js';

export async function sealPrinterAccessCode(publicKey: string, settings: PrinterConfigPayload, accessCode: string) {
  const encoder = new TextEncoder();
  const code = encoder.encode(accessCode);
  try {
    if (code.length < 1 || code.length > 64 || code.includes(0)) {
      throw new RangeError('Enter a LAN access code of 1 to 64 bytes.');
    }
    const { subtle } = crypto;
    const curve = { name: 'ECDH', namedCurve: 'P-256' };
    const controller = await subtle.importKey('raw', Uint8Array.from(atob(publicKey), c => c.charCodeAt(0)), curve, false, []);
    const ephemeral = await subtle.generateKey(curve, false, ['deriveBits']);
    const peer = new Uint8Array(await subtle.exportKey('raw', ephemeral.publicKey));
    const shared = new Uint8Array(await subtle.deriveBits({ name: 'ECDH', public: controller }, ephemeral.privateKey, 256));
    const material = await subtle.importKey('raw', shared, 'HKDF', false, ['deriveKey']).finally(() => shared.fill(0));
    const iv = crypto.getRandomValues(new Uint8Array(12));
    const key = await subtle.deriveKey({ name: 'HKDF', hash: 'SHA-256', salt: iv,
      info: encoder.encode('p1s-printer-config-v1') }, material, { name: 'AES-GCM', length: 128 }, false, ['encrypt']);
    const additionalData = encoder.encode(`${Number(settings.enabled)}|${settings.ipv4}|${settings.serial}|${settings.expectedRevision}`);
    const ciphertext = new Uint8Array(await subtle.encrypt({ name: 'AES-GCM', iv, additionalData }, key, code));
    return btoa(String.fromCharCode(...peer, ...iv, ...ciphertext));
  } finally {
    code.fill(0);
  }
}
