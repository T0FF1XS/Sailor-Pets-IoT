// Sends alert messages by Telegram and/or email. Each channel turns on when its variables are set.
const env = process.env;

export const channels = () => ({
  telegram: !!(env.TELEGRAM_BOT_TOKEN && env.TELEGRAM_CHAT_ID),
  email: !!(env.RESEND_API_KEY && env.ALERT_EMAIL),
});

const post = async (url, body, headers = {}) => {
  const res = await fetch(url, {
    method: 'POST',
    headers: { 'content-type': 'application/json', ...headers },
    body: JSON.stringify(body),
    signal: AbortSignal.timeout(6000),
  });
  if (!res.ok) throw new Error('HTTP ' + res.status);
};

// Returns { telegram: 'sent' | 'failed: ...', email: ... } for the channels that are set up
export async function notify(title, text) {
  const jobs = {};
  if (channels().telegram)
    jobs.telegram = post(`https://api.telegram.org/bot${env.TELEGRAM_BOT_TOKEN}/sendMessage`,
      { chat_id: env.TELEGRAM_CHAT_ID, text: `${title}\n${text}` });
  if (channels().email)
    jobs.email = post('https://api.resend.com/emails', {
      from: env.ALERT_FROM || 'Sailor Pets <onboarding@resend.dev>',
      to: env.ALERT_EMAIL.split(',').map((x) => x.trim()),
      subject: title,
      text,
    }, { authorization: `Bearer ${env.RESEND_API_KEY}` });
  const out = {};
  for (const [name, job] of Object.entries(jobs))
    out[name] = await job.then(() => 'sent', (e) => { console.error('alert', name, e.message); return 'failed: ' + e.message; });
  return out;
}
