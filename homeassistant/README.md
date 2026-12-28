# Home Assistant — treadmill fitness add-ons

Companion HA config for the ESP32 iFit treadmill bridge (`../firmware`). The
firmware publishes raw speed, incline, and connectivity over MQTT; these files
derive workout session metrics and add a **Fitness dashboard**.

<p align="center">
  <img src="images/dashboard-run.jpg" alt="Fitness dashboard — Run view, live" width="320">
</p>

*Live "Run" view: speed / incline / burn gauges, session stats (distance, pace,
calories from real body weight), and the workout speed profile — streaming
treadmill → ESP32 → MQTT → Home Assistant.*

## Files
- `templates/treadmill_calories.yaml` — template sensors: `treadmill_burn_rate`
  (kcal/h, ACSM model), `treadmill_pace` (min/mi), `treadmill_energy_today` (kcal).
- `treadmill_session.yaml` — derived moving state, pause grace timer, session elapsed
  time, distance, calories, state, and reset/end controls.
- `dashboards/fitness.yaml` — 4-view dashboard (Run / Body / Trends / Suite).

## One thing to set: your weight entity
Both files have a placeholder **`sensor.YOUR_BODY_WEIGHT`** — replace it with your
body-weight entity (e.g. from a smart scale). kg or lb both work; the unit is
auto-detected. In the dashboard's *Body* view, optional body-composition rows are
commented out — swap in your scale's entities or delete them.

## Install
1. Copy `templates/treadmill_calories.yaml` into your HA `config/templates/` dir
   (config must include `template: !include_dir_merge_list templates/`), edit the
   weight placeholder, then **Developer Tools → YAML → Template entities → Reload**.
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
- A stop is debounced by `input_number.treadmill_stop_debounce_seconds`.
- Pausing freezes elapsed time, distance, and calories.
- Returning to speed within `input_number.treadmill_pause_grace_minutes` resumes
  the same session. The grace period is 5 minutes by default.
- Restarting before the grace timer expires resumes the timer according to HA
  timer restore behavior.
- Use the reset or end buttons on the dashboard to control the session manually.

## Calorie model
ACSM walking/running metabolic equations → VO₂ → kcal, scaled by your live weight:
`kcal/min = VO₂(ml/kg/min) × weight_kg / 1000 × 5`, integrated over time. Because it
uses your real weight (not the treadmill's default-weight guess), it's accurate and
suitable as the "active energy" for an Apple Health / Health Connect workout.
