// Sailor Pets stockroom monitor API (Netlify Function + Neon Postgres)
// Routes: POST /api/record (ESP32) | POST /api/login | POST /api/logout | GET /api/me
//         GET /api/sensors | GET /api/history | GET /api/export
//         GET/PUT /api/settings | POST /api/settings/test
//         POST /api/rooms | PUT /api/rooms/:id | PUT /api/rooms/:id/pir | PUT /api/rooms/:id/mute | DELETE /api/rooms/:id
import { createHmac, timingSafeEqual } from 'node:crypto';
import { q, setup, hasDb, getSettings, saveSettings } from '../lib/db.mjs';
import { notify, channels } from '../lib/alerts.mjs';

const env = process.env;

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
const yes = (v) => [true, 1, '1', 'true'].includes(v);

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
// nodata | offline | ok | warning | danger   (s = settings)
const statusOf = (r, live, s) => {
  if (!r.logged_at) return 'nodata';
  if (live && Date.now() - new Date(r.logged_at) > s.offline_min * 60000) return 'offline';
  if (r.gas_status === 'DANGER') return 'danger';
  if (Number(r.temperature) > s.temp_max || Number(r.humidity) > s.hum_max || r.gas_status === 'WARNING') return 'warning';
  return 'ok';
};

// ---------- PIR motion sensor: on | off | schedule (Philippine time, overnight windows allowed) ----------
const hhmm = (t) => String(t ?? '').slice(0, 5);
const pirActive = (r) => {
  if (r.pir_mode === 'on') return true;
  if (r.pir_mode === 'off') return false;
  const m = new Date(Date.now() + 8 * 36e5);                       // Asia/Manila = UTC+8
  const now = m.getUTCHours() * 60 + m.getUTCMinutes(), day = m.getUTCDay();
  const [s, e] = [hhmm(r.pir_start), hhmm(r.pir_end)].map((t) => +t.slice(0, 2) * 60 + +t.slice(3));
  const days = String(r.pir_days).split(','), on = (d) => days.includes(String(d));
  if (s === e) return on(day);                                      // same time = all day
  if (s < e) return on(day) && now >= s && now < e;
  return (now >= s && on(day)) || (now < e && on((day + 6) % 7));   // overnight: after midnight belongs to yesterday's schedule
};

// ---------- alerts: one message when gas starts, one when it clears, one when a room is back ----------
// The UPDATE ... RETURNING claims each alert once, even if two readings arrive together.
const sendAlerts = async (room, roomId, gas, rise, s) => {
  if (room.offline_alerted) {
    const [done] = await q('UPDATE storage_rooms SET offline_alerted=false WHERE room_id=$1 AND offline_alerted RETURNING room_id', [roomId]);
    if (done && s.alert_offline) await notify('✅ Room back online', `${room.room_name} is sending readings again.`);
  }
  if (gas === 'DANGER' && s.alert_gas && !room.gas_alerted) {
    const [done] = await q('UPDATE storage_rooms SET gas_alerted=true WHERE room_id=$1 AND NOT gas_alerted RETURNING room_id', [roomId]);
    if (done) await notify('🔥 GAS / SMOKE ALERT', `${room.room_name}: gas detected (rise +${rise ?? '?'}). Check the stockroom now.`);
  }
  if (gas === 'GOOD' && room.gas_alerted) {
    const [done] = await q('UPDATE storage_rooms SET gas_alerted=false WHERE room_id=$1 AND gas_alerted RETURNING room_id', [roomId]);
    if (done && s.alert_gas) await notify('✅ Air is back to normal', `${room.room_name}: gas level is GOOD again.`);
  }
};

// ---------- history and export ----------
const RANGES = { '6h': ['6 hours', '5 minutes'], '24h': ['24 hours', '15 minutes'], '7d': ['7 days', '1 hour'] }; // [how far back, chart bucket]
const MAX_ROWS = 80000;                                             // keeps the CSV under Netlify's 6 MB reply limit
const text = (v) => { let t = String(v ?? ''); if (/^[=+\-@]/.test(t)) t = "'" + t; return /[",\r\n]/.test(t) ? `"${t.replace(/"/g, '""')}"` : t; };

// ---------- settings: [label, min, max] ----------
const RULES = {
  temp_max: ['Temperature limit', 0, 80], hum_max: ['Humidity limit', 1, 100],
  offline_min: ['Offline time', 1, 1440], keep_days: ['Keep readings', 1, 365], mute_minutes: ['Mute time', 1, 240],
};
const WHOLE = ['offline_min', 'keep_days', 'mute_minutes'];

const body = async (req) => {
  const raw = await req.text();
  if ((req.headers.get('content-type') || '').includes('json')) { try { return JSON.parse(raw); } catch { return {}; } }
  return Object.fromEntries(new URLSearchParams(raw));
};

export default async (req) => {
  const url = new URL(req.url);
  const route = url.pathname.replace(/^\/api\/?/, '').split('/').filter(Boolean);
  const [name, id] = route;
  const method = req.method;

  try {
    if (!hasDb()) return fail('DATABASE_URL is not set', 500);
    await setup();

    // ESP32 posts readings here. The reply tells it whether the PIR runs and whether the buzzer is muted.
    if (name === 'record' && method === 'POST') {
      const b = await body(req);
      const key = b.key || req.headers.get('x-sensor-key');
      if (!env.SENSOR_KEY || !same(key, env.SENSOR_KEY)) return fail('Wrong key', 401);
      const roomId = parseInt(b.room_id, 10);
      const [t, h, raw, rise] = [num(b.temperature), num(b.humidity), num(b.gas_raw), num(b.gas_rise)];
      if (!(roomId > 0) || (t === null && h === null && raw === null)) return fail('Missing or wrong fields');
      const gas = ['GOOD', 'WARNING', 'DANGER', 'WARMING UP'].includes(String(b.gas_status).toUpperCase())
        ? String(b.gas_status).toUpperCase() : null;
      const [room] = await q(`SELECT room_name, pir_mode, pir_start, pir_end, pir_days, gas_alerted, offline_alerted,
        COALESCE(muted_until > now(), false) AS muted FROM storage_rooms WHERE room_id=$1`, [roomId]);
      if (!room) return fail('Unknown room', 422);
      const pir = pirActive(room);
      const motion = pir && ['1', 'true', 'yes'].includes(String(b.motion).toLowerCase());
      try {
        await q(`INSERT INTO sensor_logs (room_id, temperature, humidity, gas_raw, gas_rise, gas_status, motion)
                 VALUES ($1,$2,$3,$4,$5,$6,$7)`, [roomId, t, h, raw, rise, gas, motion]);
      } catch { return fail('Reading rejected', 422); }
      const s = await getSettings();
      // occasionally drop readings older than the "keep readings" setting
      if (Math.random() < 0.01) await q(`DELETE FROM sensor_logs WHERE logged_at < now() - make_interval(days => $1)`, [s.keep_days]);
      await sendAlerts(room, roomId, gas, rise, s);
      return json({ ok: true, pir: pir ? 1 : 0, mute: room.muted ? 1 : 0 });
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
      const s = await getSettings();
      const rooms = await q(`
        SELECT r.room_id, r.room_name, r.location, l.temperature, l.humidity, l.gas_raw, l.gas_rise,
               l.gas_status, l.motion, l.logged_at, r.pir_mode, r.pir_start, r.pir_end, r.pir_days, r.muted_until,
               COALESCE(r.muted_until > now(), false) AS muted,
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
        ok: true, now: new Date().toISOString(),
        limits: { temp: s.temp_max, hum: s.hum_max, offline: s.offline_min, mute: s.mute_minutes },
        rooms: rooms.map((r) => ({ ...r, pir_start: hhmm(r.pir_start), pir_end: hhmm(r.pir_end), pir_active: pirActive(r), status: statusOf(r, true, s) })),
        logs: logs.map((r) => ({ ...r, status: statusOf(r, false, s) })),
      });
    }

    // Temperature and humidity averages for the charts
    if (name === 'history' && method === 'GET') {
      const roomId = parseInt(url.searchParams.get('room'), 10);
      if (!(roomId > 0)) return fail('Choose a room');
      const [span, step] = RANGES[url.searchParams.get('range')] || RANGES['24h'];
      const points = await q(`
        SELECT date_bin($1::interval, logged_at, TIMESTAMPTZ '2000-01-01 00:00+00') AS t,
               round(avg(temperature), 1) AS temperature, round(avg(humidity), 1) AS humidity
        FROM sensor_logs WHERE room_id=$2 AND logged_at > now() - $3::interval
        GROUP BY 1 ORDER BY 1`, [step, roomId, span]);
      const [sum] = await q(`
        SELECT count(*)::int AS readings, min(temperature) AS tmin, round(avg(temperature), 1) AS tavg, max(temperature) AS tmax,
               min(humidity) AS hmin, round(avg(humidity), 1) AS havg, max(humidity) AS hmax, max(gas_rise) AS gas_peak
        FROM sensor_logs WHERE room_id=$1 AND logged_at > now() - $2::interval`, [roomId, span]);
      const n = (v) => (v == null ? null : Number(v));
      return json({
        ok: true, now: new Date().toISOString(),
        points: points.map((p) => ({ t: p.t, temperature: n(p.temperature), humidity: n(p.humidity) })),
        summary: Object.fromEntries(Object.entries(sum).map(([k, v]) => [k, n(v)])),
      });
    }

    // CSV report of the raw readings
    if (name === 'export' && method === 'GET') {
      const [span] = RANGES[url.searchParams.get('range')] || RANGES['24h'];
      const room = url.searchParams.get('room');
      const roomId = room === 'all' ? null : parseInt(room, 10);
      if (room !== 'all' && !(roomId > 0)) return fail('Choose a room');
      const rows = await q(`
        SELECT to_char(l.logged_at AT TIME ZONE 'Asia/Manila', 'YYYY-MM-DD HH24:MI:SS') AS t, r.room_name,
               l.temperature, l.humidity, l.gas_raw, l.gas_rise, l.gas_status, l.motion
        FROM sensor_logs l JOIN storage_rooms r USING (room_id)
        WHERE l.logged_at > now() - $1::interval AND ($2::int IS NULL OR l.room_id = $2::int)
        ORDER BY l.logged_at DESC LIMIT $3`, [span, roomId, MAX_ROWS + 1]);
      const capped = rows.length > MAX_ROWS;
      if (capped) rows.pop();
      const lines = ['Time (Philippine),Room,Temperature (C),Humidity (%),Gas raw,Gas rise,Gas status,Motion',
        ...rows.reverse().map((r) => [r.t, text(r.room_name), r.temperature ?? '', r.humidity ?? '', r.gas_raw ?? '',
          r.gas_rise ?? '', text(r.gas_status), r.motion ? 1 : 0].join(','))];
      return new Response('\uFEFF' + lines.join('\r\n') + '\r\n', { headers: {
        'content-type': 'text/csv; charset=utf-8', 'cache-control': 'no-store',
        'content-disposition': `attachment; filename="sailor-pets-readings-${url.searchParams.get('range') || '24h'}.csv"`,
        ...(capped ? { 'x-truncated': '1' } : {}),
      } });
    }

    // Settings page
    if (name === 'settings' && id === 'test' && method === 'POST') {
      const sent = await notify('🔔 Test alert', 'Sailor Pets Stockroom Monitor can reach you.');
      if (!Object.keys(sent).length) return fail('No alert channel is set up yet. Add the Telegram or email variables in Netlify.');
      return json({ ok: true, sent });
    }
    if (name === 'settings' && method === 'GET') {
      return json({ ok: true, settings: await getSettings(), channels: channels() });
    }
    if (name === 'settings' && method === 'PUT') {
      const b = await body(req), clean = {};
      for (const [k, [label, lo, hi]] of Object.entries(RULES)) {
        let v = Number(b[k]);
        if (b[k] === '' || b[k] == null || !(v >= lo && v <= hi)) return fail(`${label} must be between ${lo} and ${hi}`);
        clean[k] = WHOLE.includes(k) ? Math.round(v) : Math.round(v * 10) / 10;
      }
      clean.alert_gas = yes(b.alert_gas) ? 1 : 0;
      clean.alert_offline = yes(b.alert_offline) ? 1 : 0;
      await saveSettings(clean);
      return json({ ok: true });
    }

    if (name === 'rooms' && route[2] === 'pir' && method === 'PUT' && Number(id) > 0) {
      const b = await body(req), mode = ['on', 'off', 'schedule'].includes(b.mode) ? b.mode : null;
      if (!mode) return fail('Choose On, Off or Schedule');
      let start = null, end = null, days = null;
      if (mode === 'schedule') {
        const ok = /^([01]\d|2[0-3]):[0-5]\d$/;
        if (!ok.test(b.start) || !ok.test(b.end)) return fail('Enter a start and end time');
        days = [...new Set((Array.isArray(b.days) ? b.days : []).map(String).filter((d) => /^[0-6]$/.test(d)))].sort().join(',');
        if (!days) return fail('Pick at least one day');
        [start, end] = [b.start, b.end];
      }
      await q(`UPDATE storage_rooms SET pir_mode=$1, pir_start=COALESCE($2::time, pir_start),
               pir_end=COALESCE($3::time, pir_end), pir_days=COALESCE($4, pir_days) WHERE room_id=$5`, [mode, start, end, days, id]);
      return json({ ok: true });
    }

    // Mute the buzzer for the "mute time" setting, or unmute. It switches itself back on, so a real alarm is never silenced for good.
    if (name === 'rooms' && route[2] === 'mute' && method === 'PUT' && Number(id) > 0) {
      const b = await body(req);
      if (yes(b.muted)) {
        const s = await getSettings();
        await q('UPDATE storage_rooms SET muted_until = now() + make_interval(mins => $1) WHERE room_id=$2', [s.mute_minutes, id]);
      } else await q('UPDATE storage_rooms SET muted_until = NULL WHERE room_id=$1', [id]);
      return json({ ok: true });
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
