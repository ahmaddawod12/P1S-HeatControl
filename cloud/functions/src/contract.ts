export const STATUS_STALE_MS = 45_000;
export const STATUS_FUTURE_TOLERANCE_MS = 5_000;
export const COMMAND_TTL_MS = 30_000;
export const PAIRING_CODE_TTL_MS = 300_000;
export const MAX_COMMAND_SEQUENCE = 4_294_967_295;
export const MIN_RESTART_DROP_C = 0.5;
export const MAX_RESTART_DROP_C = 20;
export const FUNCTION_REGION = 'us-central1';
export const EMULATOR_PROJECT = 'demo-p1s-heat';
export const EMULATOR_DATABASE_URL = `https://${EMULATOR_PROJECT}-default-rtdb.firebaseio.com`;

export const commandLabels = {
  'heat.setTarget': 'Set target',
  'heat.setRestart': 'Set restart temperature',
  'heat.enable': 'Enable heat',
  'heat.disable': 'Disable heat',
  'heat.ackFault': 'Acknowledge fault',
  'sensor.setCalibration': 'Set calibration',
  'printer.monitorStart': 'Start Monitor P1S',
  'printer.monitorStop': 'Stop monitoring',
  'printer.configure': 'Save printer settings',
  'firmware.update': 'Start firmware update',
} as const;

export type CommandType = keyof typeof commandLabels;
export type CommandAction = { type: Exclude<CommandType, 'printer.configure'>; payload: Record<string, number> } |
  { type: 'printer.configure'; payload: PrinterConfigPayload };

export type CommandRequest = CommandAction & {
  deviceUid: string;
  requestId: string;
  disableRevision: number;
  sessionId?: string;
};

export type Command = CommandAction & {
  id: string;
  sequence: number;
  sessionId: string;
  issuedAt: number;
  expiresAt: number;
};

export interface CommandResult {
  id: string;
  status: 'applied' | 'rejected' | 'expired';
  reason: string;
  timestamp: number;
}

export interface CommandReceipt {
  id: string;
  expiresAt: number;
  sessionId: string;
}

export interface PairingReceipt {
  deviceUid: string;
  expiresAt: number;
}

export interface PrinterConnectionSettings {
  ipv4: string;
  serial: string;
  enabled: boolean;
}

export interface PrinterConfigPayload extends PrinterConnectionSettings {
  expectedRevision: number;
  sealedAccessCode?: string;
}

export interface PrinterConfigStatus extends PrinterConnectionSettings {
  publicKey: string;
  accessCodeSet: boolean;
  revision: number;
}

interface StatusSnapshot {
  schemaVersion: 1;
  updatedAt: number;
  name: string;
  boardId?: string;
  firmwareVersion: string;
  state: string;
  fault: string;
  targetC: number;
  restartC?: number;
  calibrationOffsetC: number;
  temperatureValid: boolean;
  temperatureC?: number;
  heatEnabled: boolean;
  heaterOn: boolean;
  fanOn: boolean;
  printerConfigured: boolean;
  canMonitor: boolean;
  printerConnected: boolean;
  printerStateKnown: boolean;
  printerState: number;
  monitorPhase: number;
  canUpdate?: boolean;
  updatePhase: number;
  updateResult: number;
  updateReceived: number;
  updateTotal: number;
  heap?: { freeBytes: number; minimumFreeBytes: number };
  commandReady: boolean;
  sessionId: string;
}

interface BaselineStatus extends StatusSnapshot {
  restorePending?: never;
  restartC: number;
  canUpdate: boolean;
  printerLinkFailure: number;
  monitorHold: number;
  monitorEnd: number;
  monitorWaitMs: number;
  monitorRecoveryMs: number;
  printerConfig?: PrinterConfigStatus;
}

interface PilotStatus extends StatusSnapshot {
  restorePending: boolean;
  printerConfig?: never;
}

export type LatestStatus = BaselineStatus | PilotStatus;

export function isRecord(value: unknown): value is Record<string, unknown> {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

export function canRequestFirmwareUpdate(latest: unknown): boolean {
  return isRecord(latest) && latest.restorePending === undefined && latest.canUpdate === true &&
    latest.heatEnabled === false && latest.heaterOn === false && latest.fanOn === false &&
    latest.monitorPhase === 0 &&
    (latest.updatePhase === 0 || latest.updatePhase === 7 || latest.updatePhase === 8);
}

export function isUid(value: unknown): value is string {
  return typeof value === 'string' && /^[A-Za-z0-9_-]{1,128}$/.test(value);
}

export function isRequestId(value: unknown): value is string {
  return typeof value === 'string' && /^[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/.test(value);
}

export function isCommandSession(value: unknown): value is string {
  return typeof value === 'string' && /^[0-9a-f]{32}$/.test(value);
}

export function isDisableRevision(value: unknown): value is number {
  return typeof value === 'number' && Number.isInteger(value) && value >= 0 && value <= MAX_COMMAND_SEQUENCE;
}

export function isFresh(updatedAt: unknown, now: number): updatedAt is number {
  return typeof updatedAt === 'number' && Number.isSafeInteger(updatedAt) &&
    updatedAt > 0 && updatedAt <= now + STATUS_FUTURE_TOLERANCE_MS && now - updatedAt < STATUS_STALE_MS;
}

export function isRestartForTarget(restartC: unknown, targetC: unknown): boolean {
  if (typeof restartC !== 'number' || typeof targetC !== 'number') return false;
  const drop = targetC - restartC;
  return drop >= MIN_RESTART_DROP_C && drop <= MAX_RESTART_DROP_C;
}

function isPrinterIpv4(value: unknown): value is string {
  if (typeof value !== 'string' || value.length > 15) return false;
  const parts = value.split('.');
  return parts.length === 4 && parts.every(part => /^(0|[1-9][0-9]{0,2})$/.test(part) && Number(part) <= 255);
}

function isPrinterSerial(value: unknown): value is string {
  return typeof value === 'string' && /^[A-Za-z0-9]{1,32}$/.test(value);
}

function isBase64(value: unknown, minimum: number, maximum: number): value is string {
  if (typeof value !== 'string' || value.length > Math.ceil(maximum / 3) * 4 ||
      value.length % 4 !== 0 || !/^[A-Za-z0-9+/]+={0,2}$/.test(value)) return false;
  const padding = value.endsWith('==') ? 2 : Number(value.endsWith('='));
  const bytes = value.length * 3 / 4 - padding;
  return bytes >= minimum && bytes <= maximum;
}

export function readPrinterConfig(value: unknown): PrinterConfigStatus | undefined {
  if (!isRecord(value) || Object.keys(value).length !== 6 || !isBase64(value.publicKey, 65, 65) ||
      typeof value.enabled !== 'boolean' || typeof value.accessCodeSet !== 'boolean') return;
  const { ipv4, serial, enabled, accessCodeSet, publicKey, revision } = value;
  if (!isStatusInteger(revision, 0xffff_ffff)) return;
  if (!(isPrinterIpv4(ipv4) && isPrinterSerial(serial)) &&
      !(ipv4 === '' && serial === '' && !enabled && !accessCodeSet)) return;
  return { ipv4, serial, enabled, accessCodeSet, publicKey, revision };
}

export function readCommandAction(type: unknown, payload: unknown): CommandAction | undefined {
  if (typeof type !== 'string' || !Object.hasOwn(commandLabels, type) || !isRecord(payload)) return;
  const commandType = type as CommandType;
  const keys = Object.keys(payload);
  if (commandType === 'printer.configure') {
    const { ipv4, serial, enabled, expectedRevision, sealedAccessCode } = payload;
    const hasCode = Object.hasOwn(payload, 'sealedAccessCode');
    if (!isPrinterIpv4(ipv4) || !isPrinterSerial(serial) || typeof enabled !== 'boolean' ||
        !isStatusInteger(expectedRevision, 0xffff_ffff) || keys.length !== (hasCode ? 5 : 4) ||
        (hasCode && !isBase64(sealedAccessCode, 94, 157))) return;
    return { type: commandType, payload: { ipv4, serial, enabled, expectedRevision,
      ...(typeof sealedAccessCode === 'string' ? { sealedAccessCode } : {}) } };
  }
  if (commandType === 'heat.setTarget' || commandType === 'heat.setRestart') {
    const field = commandType === 'heat.setTarget' ? 'targetC' : 'restartC';
    const value = payload[field];
    const minimum = field === 'targetC' ? 0 : -MAX_RESTART_DROP_C;
    const maximum = field === 'targetC' ? 80 : 80 - MIN_RESTART_DROP_C;
    if (keys.length === 1 && typeof value === 'number' &&
        Number.isInteger(value * 2) && value >= minimum && value <= maximum) {
      return { type: commandType, payload: { [field]: value } };
    }
    return;
  }
  if (commandType === 'sensor.setCalibration') {
    const value = payload.calibrationOffsetC;
    if (keys.length === 1 && typeof value === 'number' && Number.isFinite(value) &&
        value >= -10 && value <= 10) {
      return { type: commandType, payload: { calibrationOffsetC: value } };
    }
    return;
  }
  if (keys.length === 0) return { type: commandType, payload: {} };
}

const statusStrings = ['name', 'firmwareVersion', 'state', 'fault', 'sessionId'] as const;
const statusNumbers = ['updatedAt', 'targetC', 'calibrationOffsetC', 'printerState',
  'monitorPhase', 'updatePhase', 'updateResult', 'updateReceived', 'updateTotal'] as const;
const statusFlags = ['temperatureValid', 'heatEnabled', 'heaterOn', 'fanOn', 'printerConfigured',
  'canMonitor', 'printerConnected', 'printerStateKnown', 'commandReady'] as const;
const statusFields = [
  ...statusStrings, ...statusNumbers, ...statusFlags, 'schemaVersion', 'boardId',
  'temperatureC', 'restartC', 'canUpdate', 'heap',
];
const pilotStatusFields = new Set([...statusFields, 'restorePending']);
const baselineStatusFields = new Set([
  ...statusFields, 'printerLinkFailure', 'monitorHold', 'monitorEnd',
  'monitorWaitMs', 'monitorRecoveryMs', 'printerConfig',
]);

function isStatusInteger(value: unknown, max: number): value is number {
  return typeof value === 'number' && Number.isInteger(value) && value >= 0 && value <= max;
}

function isHeapStatus(value: unknown): boolean {
  return isRecord(value) && isStatusInteger(value.freeBytes, 0xffff_ffff) &&
    isStatusInteger(value.minimumFreeBytes, 0xffff_ffff) &&
    value.minimumFreeBytes <= value.freeBytes;
}

export function readLatest(value: unknown): LatestStatus | undefined {
  if (!isRecord(value) || value.schemaVersion !== 1 ||
      !statusStrings.every(key => typeof value[key] === 'string') ||
      !statusNumbers.every(key => typeof value[key] === 'number' && Number.isFinite(value[key])) ||
      !statusFlags.every(key => typeof value[key] === 'boolean') ||
      (value.boardId !== undefined && (typeof value.boardId !== 'string' || !/^[0-9A-F]{12}$/.test(value.boardId))) ||
      (value.restartC !== undefined && !isRestartForTarget(value.restartC, value.targetC)) ||
      (value.canUpdate !== undefined && typeof value.canUpdate !== 'boolean') ||
      (value.heap !== undefined && !isHeapStatus(value.heap)) ||
      (value.temperatureValid && (typeof value.temperatureC !== 'number' || !Number.isFinite(value.temperatureC)))) {
    return;
  }

  const keys = Object.keys(value);
  if (typeof value.restorePending === 'boolean' && keys.every(key => pilotStatusFields.has(key))) {
    return value as unknown as PilotStatus;
  }
  if (keys.some(key => !baselineStatusFields.has(key)) ||
      value.restartC === undefined || value.canUpdate === undefined ||
      !isStatusInteger(value.printerLinkFailure, 5) ||
      !isStatusInteger(value.monitorHold, 4) ||
      !isStatusInteger(value.monitorEnd, 8) ||
      !isStatusInteger(value.monitorWaitMs, 3_600_000) ||
      !isStatusInteger(value.monitorRecoveryMs, 300_000) ||
      (value.printerConfig !== undefined && !readPrinterConfig(value.printerConfig))) {
    return;
  }
  return value as unknown as BaselineStatus;
}

export function readResult(value: unknown, id: string): CommandResult | undefined {
  if (!isRecord(value) || value.id !== id || typeof value.timestamp !== 'number' || !Number.isSafeInteger(value.timestamp) ||
      typeof value.reason !== 'string') return;
  if (value.status === 'applied' || value.status === 'rejected' || value.status === 'expired') {
    return { id, status: value.status, reason: value.reason, timestamp: value.timestamp };
  }
}
