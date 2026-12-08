// Sailor Pets stockroom monitor API (Netlify Function + Neon Postgres)
// Routes: POST /api/record (ESP32) | POST /api/login | POST /api/logout | GET /api/me
//         GET /api/sensors | POST /api/rooms | PUT /api/rooms/:id | DELETE /api/rooms/:id
import { neon } from '@neondatabase/serverless';
import { createHmac, timingSafeEqual } from 'node:crypto';

const env = process.env;
const sql = neon(env.DATABASE_URL || env.NETLIFY_DATABASE_URL);
const q = (text, params = []) => sql.query(text, params);

const TEMP_MAX = Number(env.TEMP_MAX) || 30;       // warning limits (same as config.php)
const HUM_MAX = Number(env.HUMIDITY_MAX) || 70;
const OFFLINE_MS = 5 * 60 * 1000;                  // no reading for 5 min = offline

const json = (data, status = 200, headers = {}) =>
  new Response(JSON.stringify(data), {
    status,
    headers: { 'content-type': 'application/json', 'cache-control': 'no-store', ...headers },
  });
const fail = (error, status = 400) => json({ ok: false, error }, status);
const same = (a, b) => {
  a = Buffer.from(String(a ?? '')); b = Buffer.from(String(b ?? ''));
  return a.length === b.length && timingSafeEqual(a, b);
};
const num = (v) => (v === '' || v == null || isNaN(v) ? null : Number(v));

// ---------- schema (auto-setup on first request) ----------
let ready;
const setup = () => (ready ??= (async () => {
  await q(`CREATE TABLE IF NOT EXISTS storage_rooms (
    room_id SERIAL PRIMARY KEY, room_name VARCHAR(50) NOT NULL, location VARCHAR(100))`);
  await q(`CREATE TABLE IF NOT EXISTS sensor_logs (
    log_id BIGSERIAL PRIMARY KEY,
    room_id INT NOT NULL REFERENCES storage_rooms(room_id) ON DELETE CASCADE,
    temperature NUMERIC(4,1) CHECK (temperature BETWEEN -40 AND 80),
    humidity NUMERIC(4,1) CHECK (humidity BETWEEN 0 AND 100),
    gas_raw INT, gas_rise INT, gas_status VARCHAR(12), motion BOOLEAN,
    logged_at TIMESTAMPTZ NOT NULL DEFAULT now())`);
  await q(`CREATE INDEX IF NOT EXISTS sensor_logs_room_time ON sensor_logs (room_id, logged_at DESC)`);
  await q(`CREATE TABLE IF NOT EXISTS login_attempts (
    id SERIAL PRIMARY KEY, ip TEXT, ok BOOLEAN, created_at TIMESTAMPTZ DEFAULT now())`);
  const [{ n }] = await q('SELECT count(*)::int AS n FROM storage_rooms');
  if (!n) await q(`INSERT INTO storage_rooms (room_name, location) VALUES ('Main Stockroom', 'Back of the store')`);
})());

// ---------- session (signed cookie, no DB lookup) ----------
const sign = (v) => createHmac('sha256', env.SESSION_SECRET || '').update(v).digest('base64url');
const makeCookie = () => {
  const exp = Date.now() + 7 * 864e5;
  return `sp_session=${exp}.${sign(String(exp))}; HttpOnly; Secure; SameSite=Strict; Path=/; Max-Age=${7 * 86400}`;
};
const loggedIn = (req) => {
  const m = /(?:^|;\s*)sp_session=(\d+)\.([\w-]+)/.exec(req.headers.get('cookie') || '');
  return !!(env.SESSION_SECRET && m && Number(m[1]) > Date.now() && same(m[2], sign(m[1])));
};

// ---------- status ----------
// nodata | offline | ok | warning | danger
const statusOf = (r, live) => {
  if (!r.logged_at) return 'nodata';
  if (live && Date.now() - new Date(r.logged_at) > OFFLINE_MS) return 'offline';
  if (r.gas_status === 'DANGER') return 'danger';
  if (Number(r.temperature) > TEMP_MAX || Number(r.humidity) > HUM_MAX || r.gas_status === 'WARNING') return 'warning';
  return 'ok';
};

const body = async (req) => {
  const text = await req.text();
  if ((req.headers.get('content-type') || '').includes('json')) { try { return JSON.parse(text); } catch { return {}; } }
  return Object.fromEntries(new URLSearchParams(text));
};

export default async (req) => {
  const route = new URL(req.url).pathname.replace(/^\/api\/?/, '').split('/').filter(Boolean);
  const [name, id] = route;
  const method = req.method;

  try {
    if (!env.DATABASE_URL && !env.NETLIFY_DATABASE_URL) return fail('DATABASE_URL is not set', 500);
    await setup();

    // ESP32 posts readings here (same fields as the PHP SensorController::record)
    if (name === 'record' && method === 'POST') {
      const b = await body(req);
      const key = b.key || req.headers.get('x-sensor-key');
      if (!env.SENSOR_KEY || !same(key, env.SENSOR_KEY)) return fail('Wrong key', 401);
      const roomId = parseInt(b.room_id, 10);
      const [t, h, raw, rise] = [num(b.temperature), num(b.humidity), num(b.gas_raw), num(b.gas_rise)];
      if (!(roomId > 0) || (t === null && h === null && raw === null)) return fail('Missing or wrong fields');
      const gas = ['GOOD', 'WARNING', 'DANGER', 'WARMING UP'].includes(String(b.gas_status).toUpperCase())
        ? String(b.gas_status).toUpperCase() : null;
      const motion = ['1', 'true', 'yes'].includes(String(b.motion).toLowerCase());
      try {
        await q(`INSERT INTO sensor_logs (room_id, temperature, humidity, gas_raw, gas_rise, gas_status, motion)
                 VALUES ($1,$2,$3,$4,$5,$6,$7)`, [roomId, t, h, raw, rise, gas, motion]);
      } catch { return fail('Reading rejected', 422); }
      // keep the free tier small: occasionally drop readings older than 30 days
      if (Math.random() < 0.01) await q(`DELETE FROM sensor_logs WHERE logged_at < now() - interval '30 days'`);
      return json({ ok: true });
    }

    if (name === 'login' && method === 'POST') {
      const ip = req.headers.get('x-nf-client-connection-ip') || 'unknown';
      const [{ n }] = await q(`SELECT count(*)::int AS n FROM login_attempts
        WHERE ip=$1 AND NOT ok AND created_at > now() - interval '15 minutes'`, [ip]);
      if (n >= 5) return fail('Too many attempts. Try again in 15 minutes.', 429);
      const b = await body(req);
      const ok = !!(env.OWNER_EMAIL && env.OWNER_PASSWORD && env.SESSION_SECRET &&
        same(String(b.email).toLowerCase(), env.OWNER_EMAIL.toLowerCase()) && same(b.password, env.OWNER_PASSWORD));
      await q('INSERT INTO login_attempts (ip, ok) VALUES ($1,$2)', [ip, ok]);
      return ok ? json({ ok: true }, 200, { 'set-cookie': makeCookie() }) : fail('Wrong email or password', 401);
    }
    if (name === 'logout') return json({ ok: true }, 200, { 'set-cookie': 'sp_session=; HttpOnly; Secure; SameSite=Strict; Path=/; Max-Age=0' });

    // everything below needs a staff session
    if (!loggedIn(req)) return fail('Not logged in', 401);
    if (name === 'me') return json({ ok: true, email: env.OWNER_EMAIL });

    if (name === 'sensors' && method === 'GET') {
      const rooms = await q(`
        SELECT r.room_id, r.room_name, r.location, l.temperature, l.humidity, l.gas_raw, l.gas_rise,
               l.gas_status, l.motion, l.logged_at,
               (SELECT count(*) FROM sensor_logs x WHERE x.room_id = r.room_id)::int AS readings
        FROM storage_rooms r
        LEFT JOIN LATERAL (SELECT * FROM sensor_logs WHERE room_id = r.room_id ORDER BY logged_at DESC LIMIT 1) l ON true
        ORDER BY r.room_id`);
      const logs = await q(`
        SELECT l.log_id, l.room_id, r.room_name, l.temperature, l.humidity, l.gas_raw, l.gas_rise,
               l.gas_status, l.motion, l.logged_at
        FROM sensor_logs l JOIN storage_rooms r USING (room_id)
        ORDER BY l.logged_at DESC LIMIT 50`);
      return json({
        ok: true, now: new Date().toISOString(), limits: { temp: TEMP_MAX, hum: HUM_MAX },
        rooms: rooms.map((r) => ({ ...r, status: statusOf(r, true) })),
        logs: logs.map((r) => ({ ...r, status: statusOf(r, false) })),
      });
    }

    if (name === 'rooms') {
      const b = ['POST', 'PUT'].includes(method) ? await body(req) : {};
      const roomName = String(b.room_name ?? '').trim().slice(0, 50);
      const location = String(b.location ?? '').trim().slice(0, 100) || null;
      if (method === 'POST') {
        if (!roomName) return fail('Room name is required');
        const [r] = await q('INSERT INTO storage_rooms (room_name, location) VALUES ($1,$2) RETURNING room_id', [roomName, location]);
        return json({ ok: true, room_id: r.room_id }, 201);
      }
      if (method === 'PUT' && Number(id) > 0) {
        if (!roomName) return fail('Room name is required');
        await q('UPDATE storage_rooms SET room_name=$1, location=$2 WHERE room_id=$3', [roomName, location, id]);
        return json({ ok: true });
      }
      if (method === 'DELETE' && Number(id) > 0) {
        await q('DELETE FROM storage_rooms WHERE room_id=$1', [id]);
        return json({ ok: true });
      }
    }

    return fail('Not found', 404);
  } catch (e) {
    console.error(e);
    return fail('Server error', 500);
  }
};

export const config = { path: '/api/*' };
