-- Optional: the API creates these automatically on first request.
CREATE TABLE IF NOT EXISTS storage_rooms (
  room_id SERIAL PRIMARY KEY,
  room_name VARCHAR(50) NOT NULL,
  location VARCHAR(100)
);
CREATE TABLE IF NOT EXISTS sensor_logs (
  log_id BIGSERIAL PRIMARY KEY,
  room_id INT NOT NULL REFERENCES storage_rooms(room_id) ON DELETE CASCADE,
  temperature NUMERIC(4,1) CHECK (temperature BETWEEN -40 AND 80),
  humidity NUMERIC(4,1) CHECK (humidity BETWEEN 0 AND 100),
  gas_raw INT, gas_rise INT, gas_status VARCHAR(12), motion BOOLEAN,
  logged_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
CREATE INDEX IF NOT EXISTS sensor_logs_room_time ON sensor_logs (room_id, logged_at DESC);
CREATE TABLE IF NOT EXISTS login_attempts (
  id SERIAL PRIMARY KEY, ip TEXT, ok BOOLEAN, created_at TIMESTAMPTZ DEFAULT now()
);
