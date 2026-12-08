// Database connection, tables and settings. Shared by the API and the scheduled check.
import { neon } from '@neondatabase/serverless';

const env = process.env;
const url = env.DATABASE_URL || env.NETLIFY_DATABASE_URL;
const sql = url ? neon(url) : null;

export const hasDb = () => !!url;
export const q = (text, params = []) => sql.query(text, params);

// Settings the dashboard can edit. The environment variables are only the starting values.
const DEFAULTS = {
  temp_max: Number(env.TEMP_MAX) || 30,       // warning above this temperature (°C)
  hum_max: Number(env.HUMIDITY_MAX) || 70,    // warning above this humidity (%)
  offline_min: 5,                             // minutes without a reading = offline
  keep_days: 30,                              // days of readings to keep
  mute_minutes: 30,                           // how long the Mute button silences the buzzer
  alert_gas: 1,                               // send a message when gas is detected
  alert_offline: 1,                           // send a message when a room goes offline
};

export async function getSettings() {
  const s = { ...DEFAULTS };
  for (const r of await q('SELECT name, value FROM settings')) if (r.name in s) s[r.name] = Number(r.value);
  return s;
}

export async function saveSettings(values) {
  for (const [name, value] of Object.entries(values))
    await q(`INSERT INTO settings (name, value) VALUES ($1,$2)
             ON CONFLICT (name) DO UPDATE SET value = EXCLUDED.value`, [name, String(value)]);
}

// Creates the tables on the first request
let ready;
export const setup = () => (ready ??= (async () => {
  await q(`CREATE TABLE IF NOT EXISTS storage_rooms (
    room_id SERIAL PRIMARY KEY, room_name VARCHAR(50) NOT NULL, location VARCHAR(100))`);
  for (const c of [`pir_mode VARCHAR(8) NOT NULL DEFAULT 'on'`, `pir_start TIME NOT NULL DEFAULT '22:00'`,
    `pir_end TIME NOT NULL DEFAULT '06:00'`, `pir_days VARCHAR(20) NOT NULL DEFAULT '0,1,2,3,4,5,6'`,
    `muted_until TIMESTAMPTZ`,                          // buzzer muted until this time
    `gas_alerted BOOLEAN NOT NULL DEFAULT false`,      // gas message already sent
    `offline_alerted BOOLEAN NOT NULL DEFAULT false`]) // offline message already sent
    await q(`ALTER TABLE storage_rooms ADD COLUMN IF NOT EXISTS ${c}`);
  await q(`CREATE TABLE IF NOT EXISTS sensor_logs (
    log_id BIGSERIAL PRIMARY KEY,
    room_id INT NOT NULL REFERENCES storage_rooms(room_id) ON DELETE CASCADE,
    temperature NUMERIC(4,1) CHECK (temperature BETWEEN -40 AND 80),
    humidity NUMERIC(4,1) CHECK (humidity BETWEEN 0 AND 100),
    gas_raw INT, gas_rise INT, gas_status VARCHAR(12), motion BOOLEAN,
    logged_at TIMESTAMPTZ NOT NULL DEFAULT now())`);
  await q(`CREATE INDEX IF NOT EXISTS sensor_logs_room_time ON sensor_logs (room_id, logged_at DESC)`);
  await q(`CREATE INDEX IF NOT EXISTS sensor_logs_time ON sensor_logs (logged_at)`);
  await q(`CREATE TABLE IF NOT EXISTS settings (name VARCHAR(30) PRIMARY KEY, value TEXT NOT NULL)`);
  await q(`CREATE TABLE IF NOT EXISTS login_attempts (
    id SERIAL PRIMARY KEY, ip TEXT, ok BOOLEAN, created_at TIMESTAMPTZ DEFAULT now())`);
  const [{ n }] = await q('SELECT count(*)::int AS n FROM storage_rooms');
  if (!n) await q(`INSERT INTO storage_rooms (room_name, location) VALUES ('Main Stockroom', 'Back of the store')`);
})().catch((e) => { ready = null; throw e; }));
