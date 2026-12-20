import { describe, expect, test } from 'bun:test';
import { parseINI, stringifyINI, iniString } from './utils';

describe('INI multi-value keys', () => {
  test('preserves repeated ScanPath entries', () => {
    const parsed = parseINI(`
[ImageMount]
ReadOnly=1
ScanPath=/mnt/usb0
ScanPath=/mnt/usb1
`);
    expect(parsed.ImageMount.ScanPath).toEqual(['/mnt/usb0', '/mnt/usb1']);
    expect(iniString(parsed.ImageMount, 'ReadOnly')).toBe('1');
    const text = stringifyINI(parsed);
    expect(text).toContain('ScanPath=/mnt/usb0');
    expect(text).toContain('ScanPath=/mnt/usb1');
  });

  test('round-trips a single-value section', () => {
    const parsed = parseINI('[Settings]\nScanInterval=5\n');
    expect(iniString(parsed.Settings, 'ScanInterval')).toBe('5');
    expect(stringifyINI(parsed)).toContain('ScanInterval=5');
  });
});
