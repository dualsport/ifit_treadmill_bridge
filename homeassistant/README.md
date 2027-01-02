# Home Assistant — treadmill fitness add-ons

Companion HA config for the ESP32 iFit treadmill bridge (`../firmware`). The
firmware publishes raw speed, incline, and connectivity over MQTT; these files
derive workout session metrics and add a **Fitness dashboard**.

<p align="center">
  <img src="images/dashboard-run.jpg" alt="Fitness dashboard — Run view, live" width="320">
</p>

*Live "Run" view: speed / incline / burn gauges, session stats (distance, pace,
calories based on the selected user's configured weight), and the workout speed
profile — streaming treadmill → ESP32 → MQTT → Home Assistant.*

## Files
- `templates/treadmill_calories.yaml` — template sensors: `treadmill_burn_rate`
  (kcal/h, ACSM model), `treadmill_pace` (min/mi), `treadmill_energy_today` (kcal).
- `treadmill_session.yaml` — derived moving state, pause grace timer, session elapsed
  time, distance, calories, state, and reset/end controls.
- `dashboards/fitness.yaml` — 4-view dashboard (Run / Body / Trends / Suite).

## Set up the two treadmill users
The package creates adjustable weights for **Conrad** and **Michelle** in pounds,
plus a treadmill-user selector. Set both weights in the dashboard's *Body* view, then
select the person using the treadmill in the *Run* view before starting a workout. The
selected weight is used for the estimated calorie rate and session calories. The helpers
restore their values across Home Assistant restarts. To change the labels, update the
options in `treadmill_session.yaml` and the matching user checks in
`templates/treadmill_calories.yaml`. User attribution comes from this Home Assistant
selection; the treadmill does not provide a user or profile identifier over BLE.

## Install
1. Copy `templates/treadmill_calories.yaml` into your HA `config/templates/` dir
   (config must include `template: !include_dir_merge_list templates/`), then
   **Developer Tools → YAML → Template entities → Reload**.
2. Copy `treadmill_session.yaml` to `config/packages/`, enable packages with
   `homeassistant: packages: !include_dir_named packages`, then restart HA.
3. Dashboard: **Settings → Dashboards → Add → New from scratch →** open → ✏️ → ⋮ →
   **Raw configuration editor →** paste `dashboards/fitness.yaml` → Save.
   (Or register it as a YAML dashboard via `lovelace: dashboards:` in configuration.yaml.)

## Entities expected from the firmware (MQTT discovery, device "iFit Treadmill")
| Entity | Unit |
|--------|------|
| `sensor.ifit_treadmill_speed` | mph |
| `sensor.ifit_treadmill_incline` | % |
| `binary_sensor.ifit_treadmill_connectivity` | — |

## Session behavior
- The derived Moving sensor requires speed at or above the configurable
  `input_number.treadmill_moving_threshold_mph` threshold.
- BLE connectivity is reported immediately for diagnostics, while speed and
  incline remain available through brief link drops. If no fresh telemetry page
  arrives for 3 seconds, those readings become unavailable until a new page arrives.
- A disconnect shorter than the telemetry grace period does not pause or interrupt
  session metric accumulation; longer disconnects pause the session.
- A stop is debounced by `input_number.treadmill_stop_debounce_seconds`.
- Pausing freezes elapsed time, distance, and calories.
- Returning to speed within `input_number.treadmill_pause_grace_minutes` resumes
  the same session. The grace period is 5 minutes by default.
- Restarting before the grace timer expires resumes the timer according to HA
  timer restore behavior.
- Use the reset or end buttons on the dashboard to control the session manually.

## Calorie model
ACSM walking/running metabolic equations → VO₂ → kcal, scaled by the selected person's
configured weight (pounds are converted to kilograms for the calculation):
`kcal/min = VO₂(ml/kg/min) × weight_kg / 1000 × 5`, integrated over time. Because it
uses a configured weight (not the treadmill's default-weight guess), it's an estimate
suitable as the "active energy" for an Apple Health / Health Connect workout.
