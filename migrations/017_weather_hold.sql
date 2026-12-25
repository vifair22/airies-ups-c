-- Deadband for the weather override.
--
-- clear_hold_min: minutes that conditions must stay clear before the
-- override is lifted. The hourly forecast drops and re-adds a storm
-- keyword as its window rolls, and alerts lapse briefly between reissues,
-- so lifting on the first clear poll bounced the UPS in and out of HE mode.
ALTER TABLE weather_config ADD COLUMN clear_hold_min INTEGER NOT NULL DEFAULT 60;

-- Persisted override state (row present = override applied).
--
-- The hold can outlive the daemon: saving any setting restarts it. Without
-- this row, a restart during the hold forgets the override and leaves the
-- register at the severe value until the next storm.
CREATE TABLE IF NOT EXISTS weather_state (
    id               INTEGER PRIMARY KEY CHECK (id = 1),
    control_register TEXT    NOT NULL,   -- register the override was written to
    saved_value      INTEGER             -- value before the override, NULL if unread
);
