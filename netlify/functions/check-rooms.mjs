// Runs every 5 minutes. Sends a message when a room stops sending readings.
import { q, setup, hasDb, getSettings } from '../lib/db.mjs';
import { notify } from '../lib/alerts.mjs';

export default async () => {
  if (!hasDb()) return;
  await setup();
  const s = await getSettings();
  if (!s.alert_offline) return;

  // Marks each silent room once, so the message is not repeated every 5 minutes
  const rooms = await q(`
    UPDATE storage_rooms r SET offline_alerted = true
    WHERE NOT offline_alerted
      AND (SELECT max(logged_at) FROM sensor_logs WHERE room_id = r.room_id) < now() - make_interval(mins => $1)
    RETURNING r.room_name, (SELECT max(logged_at) FROM sensor_logs WHERE room_id = r.room_id) AS last_seen`,
    [s.offline_min]);

  for (const r of rooms) {
    const seen = new Date(r.last_seen).toLocaleString('en-PH', { timeZone: 'Asia/Manila', month: 'short', day: 'numeric', hour: 'numeric', minute: '2-digit' });
    await notify('⚠️ Room offline', `${r.room_name} has sent no readings since ${seen} (Philippine time). Check its power and WiFi.`);
  }
};

export const config = { schedule: '*/5 * * * *' };
