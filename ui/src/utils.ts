export const haptic = (): void => {
  if (navigator.vibrate) navigator.vibrate(5);
};

export type IniValue = string | string[];
export type IniSection = Record<string, IniValue>;
export type IniFile = Record<string, IniSection>;

export const iniString = (section: IniSection | undefined, key: string, fallback = ''): string => {
  const value = section?.[key];
  if (Array.isArray(value)) return value[0] ?? fallback;
  return value ?? fallback;
};

const appendIniValue = (section: IniSection, key: string, value: string): void => {
  const existing = section[key];
  if (existing === undefined) {
    section[key] = value;
  } else if (Array.isArray(existing)) {
    existing.push(value);
  } else {
    section[key] = [existing, value];
  }
};

export const parseINI = (text: string): IniFile => {
  const result: IniFile = {};
  let section = 'root';
  if (!text) return result;
  text.split('\n').forEach(line => {
    line = line.trim();
    if (!line || line.startsWith('#') || line.startsWith(';')) return;
    if (line.startsWith('[') && line.endsWith(']')) {
      section = line.slice(1, -1);
      result[section] = result[section] || {};
    } else if (line.includes('=')) {
      const [key, ...rest] = line.split('=');
      const val = rest.join('=');
      if (!result[section]) result[section] = {};
      appendIniValue(result[section], key.trim(), val.trim());
    } else if (section !== 'root' && line) {
      if (!result[section]) result[section] = {};
      result[section][line] = '';
    }
  });
  return result;
};

const writeIniValue = (key: string, val: IniValue): string => {
  if (Array.isArray(val))
    return val.map(item => (item === '' ? `${key}\n` : `${key}=${item}\n`)).join('');
  if (val === '' || val === null || val === undefined) return `${key}\n`;
  return `${key}=${val}\n`;
};

export const stringifyINI = (data: IniFile): string => {
  let text = '# VoidShell Config\n\n';
  Object.keys(data).forEach(section => {
    if (section !== 'root') {
      text += `[${section}]\n`;
      Object.keys(data[section]).forEach(key => {
        text += writeIniValue(key, data[section][key]);
      });
      text += '\n';
    }
  });
  return text;
};

export const formatBytes = (bytes: number, decimals = 2): string => {
  if (!+bytes) return '0 Bytes';
  const k = 1024;
  const dm = decimals < 0 ? 0 : decimals;
  const sizes = ['Bytes', 'KB', 'MB', 'GB', 'TB'];
  const i = Math.floor(Math.log(bytes) / Math.log(k));
  return `${parseFloat((bytes / Math.pow(k, i)).toFixed(dm))} ${sizes[i]}`;
};
