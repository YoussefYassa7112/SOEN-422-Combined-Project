import React, { useEffect, useState } from 'react';
import { createRoot } from 'react-dom/client';
import './styles.css';

// Use my device
const deviceId = 'blindcycle-01';

// Read JSON from Flask.
async function getData(path, options = {}) {
  const response = await fetch(path, {
    ...options,
    signal: AbortSignal.timeout(10000),
  });

  if (!response.ok) {
    throw new Error('Request failed. Check the backend and device ID.');
  }
  // Return the data I asked for
  return response.json();
}

// Component to display the status like SAFE and the css for it
function Status({ level }) {
  return (
    <span className={`status ${level || ''}`}>
      {level ? level.replaceAll('_', ' ') : 'NO DATA'}
    </span>
  );
}

// Combined project: crash alert from RideGuard (the crash detector on the same bike).
// Shows the rider what RideGuard is doing, e.g. "Emergency message sent to Robert".
function CrashBanner() {
  const [crash, setCrash] = useState(null);

  useEffect(() => {
    let active = true;
    let timer;
    async function load() {
      try {
        const data = await getData('/api/crash_status');
        if (active) setCrash(data);
      } catch {
        if (active) setCrash(null);
      } finally {
        if (active) timer = setTimeout(load, 2000);
      }
    }
    load();
    return () => { active = false; clearTimeout(timer); };
  }, []);

  if (!crash) return null;
  const contact = crash.contact_name || 'your emergency contact';
  let level = 'SAFE';
  let text = 'RideGuard: no crash detected';
  if (!crash.online) {
    level = 'STALE';
    text = 'RideGuard crash detector is offline';
  } else if (crash.state === 'SETTLE' || crash.state === 'STILL') {
    level = 'WARNING';
    text = 'RideGuard: impact detected, checking if you stopped…';
  } else if (crash.state === 'COUNTDOWN') {
    level = 'CRITICAL';
    text = 'Crash detected! Press the button on RideGuard if you are OK.';
  } else if (crash.state === 'ALERTSEND') {
    level = 'CRITICAL';
    text = crash.last_crash && crash.last_crash.notified === 'yes'
      ? `Emergency message sent to ${contact}. Press the button to tell them you are OK.`
      : 'Crash alert! Could not reach the emergency contact.';
  }
  return (
    <p className={`crash-banner ${level}`} role="status">
      {text}
    </p>
  );
}

function App() {
  // State in App

  // Store the current readings or update them
  const [readings, setReadings] = useState([]);
  // Store the recent warning-level changes
  const [alerts, setAlerts] = useState([]);
  // Store the threshold inputs
  const [warning, setWarning] = useState('');
  const [critical, setCritical] = useState('');
  // Store that the tresholds are ready and saved
  const [ready, setReady] = useState(false);
  // Store connection error
  const [error, setError] = useState('');
  // Store validation message
  const [message, setMessage] = useState('');
  // Store wether a save request is running
  const [saving, setSaving] = useState(false);
  // Store the current time
  const [now, setNow] = useState(Date.now());

  // Load thresholds once the app opens, then refresh readings every 3 seconds.
  useEffect(() => {
    // Prevents an unfinished request from updating a component that has already closed
    let active = true;
    let timer;
    let firstLoad = true;

    async function loadDashboard() {
      try {
        if (firstLoad) {
          // Load the thresholds
          const thresholds = await getData(`/api/threshold/${deviceId}`);
          if (!active) return;
          setWarning(thresholds.warning_threshold_cm);
          setCritical(thresholds.critical_threshold_cm);
          setReady(true);
          firstLoad = false;
        }
        // Get the last 5 readings
        const history = await getData(`/api/history/${deviceId}?limit=5`);
        // Get the last 3 warning changes
        const events = await getData(`/api/alerts/${deviceId}?limit=3`);
        if (!active) return;
        setReadings(history);
        setAlerts(events);
        setError('');
      } catch (error) {
        if (active) setError(error.message);
      } finally {
        if (active) timer = setTimeout(loadDashboard, 1000);
      }
    }

    loadDashboard();
    const clock = setInterval(() => setNow(Date.now()), 1000);

    // Cleanup when dashboard closed
    return () => {
      active = false;
      clearTimeout(timer);
      clearInterval(clock);
    };
  }, []);

  // Submitting the form to update tresholds
  async function saveThresholds(event) {
    // Don't reload the page
    event.preventDefault();
    setMessage('');

    if (Number(critical) <= 0 || Number(warning) > 400 || Number(critical) >= Number(warning)) {
      setMessage('Use 0 < critical < warning ≤ 400 cm.');
      return;
    }
    // Lock
    setSaving(true);
    try {
      // Update tresholds
      await getData(`/api/threshold/${deviceId}`, {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          warning_threshold_cm: Number(warning),
          critical_threshold_cm: Number(critical),
        }),
      });
      setMessage('Saved. Sent to the device with its next reading response.');
    } catch (error) {
      setMessage(error.message);
    } finally {
      // Unlock
      setSaving(false);
    }
  }

  const latest = readings[0];
  // Reading older than 15 seconds is stale
  const stale = latest && now - new Date(latest.timestamp).getTime() > 15000;
  const overallLevel = error ? 'OFFLINE' : stale ? 'STALE' : latest?.overall_risk;

  return (
    <main>
      <header>
        <div>
          <h1>BlindCycle</h1>
          <p>Rider screen · {deviceId} · <a href="/">Switch role</a></p>
        </div>
        <Status level={overallLevel} />
      </header>

      <CrashBanner />

      <p className="connection" role="status">
        {error || (latest
          ? `Last reading: ${new Date(latest.timestamp).toLocaleTimeString()}${stale ? ' · Device inactive' : ' · Updates every 3 seconds'}`
          : 'Waiting for sensor readings…')}
      </p>

      <div className="sensors">
        <section>
          <h2>Left sensor</h2>
          <p className="distance">{latest && latest.left_cm >= 0 ? latest.left_cm : '—'} <small>cm</small></p>
          <Status level={latest?.left_risk} />
        </section>
        <section>
          <h2>Right sensor</h2>
          <p className="distance">{latest && latest.right_cm >= 0 ? latest.right_cm : '—'} <small>cm</small></p>
          <Status level={latest?.right_risk} />
        </section>
      </div>
      {(stale || error) && latest && <p className="note">Distances and sensor levels above are from the last stored reading.</p>}

      <div className="bottom-row">
        <section>
          <h2>Set thresholds</h2>
          <form onSubmit={saveThresholds}>
            <label htmlFor="warning">Warning distance (cm)</label>
            <input id="warning" type="number" step="any" min="0.1" max="400" required
              value={warning} onChange={event => { setWarning(event.target.value); setMessage(''); }} disabled={!ready || saving} />

            <label htmlFor="critical">Critical distance (cm)</label>
            <input id="critical" type="number" step="any" min="0.1" max="400" required
              value={critical} onChange={event => { setCritical(event.target.value); setMessage(''); }} disabled={!ready || saving} />

            <p className="note">Critical must be smaller than warning.</p>
            <button disabled={!ready || saving || Boolean(error)}>{saving ? 'Saving…' : 'Save thresholds'}</button>
            <p className="note" role="status">{message}</p>
          </form>
        </section>

        <section>
          <h2>Recent readings</h2>
          {readings.length === 0 ? <p>No readings yet.</p> : (
            <table>
              <thead><tr><th>Time</th><th>Left</th><th>Right</th><th>Level</th></tr></thead>
              <tbody>
                {readings.map(reading => (
                  <tr key={reading.timestamp}>
                    <td>{new Date(reading.timestamp).toLocaleTimeString()}</td>
                    <td>{reading.left_cm < 0 ? 'Error' : `${reading.left_cm} cm`}</td>
                    <td>{reading.right_cm < 0 ? 'Error' : `${reading.right_cm} cm`}</td>
                    <td><Status level={reading.overall_risk} /></td>
                  </tr>
                ))}
              </tbody>
            </table>
          )}

          <h2 className="history-title">Detection history</h2>
          {alerts.length === 0 ? <p>No warning changes yet.</p> : (
            <ul>
              {alerts.map(alert => (
                <li key={alert.id}>
                  {new Date(alert.timestamp).toLocaleTimeString()} · {alert.previous_risk || 'START'} → {alert.new_risk.replaceAll('_', ' ')}
                </li>
              ))}
            </ul>
          )}
        </section>
      </div>

      <footer>↑ Device sends distances · ↓ API returns warning levels and thresholds</footer>
    </main>
  );
}

createRoot(document.getElementById('root')).render(<App />);
