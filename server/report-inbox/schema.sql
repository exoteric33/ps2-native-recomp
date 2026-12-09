-- The report inbox of the app's "Send a report" button.
-- Apply with: npx wrangler d1 execute ps2-reports --remote --file schema.sql

-- One row per report. Nothing about the sender is kept here: no address, no IP, no hash of it.
CREATE TABLE IF NOT EXISTS reports (
  id       TEXT PRIMARY KEY,           -- short id the app shows the player, e.g. K7M2QX9D
  created  TEXT NOT NULL,              -- UTC, ISO 8601
  version  TEXT NOT NULL DEFAULT '',   -- app version
  game     TEXT NOT NULL DEFAULT '',   -- game folder name
  serial   TEXT NOT NULL DEFAULT '',   -- disc code, e.g. SCUS_974.81
  contact  TEXT NOT NULL DEFAULT '',   -- only if the player typed one (GitHub name or e-mail)
  note     TEXT NOT NULL DEFAULT '',   -- what went wrong, in the player's words (optional)
  report   TEXT NOT NULL,              -- the report text the player saw on the screen
  test     INTEGER NOT NULL DEFAULT 0, -- 1 = a test report from us
  seen     INTEGER NOT NULL DEFAULT 0  -- 1 = read (set by the reader)
);
CREATE INDEX IF NOT EXISTS reports_created ON reports (created);

-- The per-sender limit: a salted hash of (day, IP), kept only for that day (deleted the next day).
-- The day is part of the hash, so the same sender cannot be followed from one day to the next.
CREATE TABLE IF NOT EXISTS senders (
  day   TEXT NOT NULL,
  hash  TEXT NOT NULL,
  count INTEGER NOT NULL,
  PRIMARY KEY (day, hash)
);

-- The global cap: reports and bytes per day.
CREATE TABLE IF NOT EXISTS days (
  day   TEXT PRIMARY KEY,
  count INTEGER NOT NULL,
  bytes INTEGER NOT NULL
);
