// secrets.example.h - copy this file to secrets.h (same folder) and fill it in.
// secrets.h is in .gitignore so the Wi-Fi password never goes on GitHub.
// Store my wifi credentials
const char *WIFI_SSID = "YOUR_WIFI_NAME";
const char *WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
// Combined server (Flask) on the RideGuard laptop, port 5000
// Upload distances and receive a warning decision
const char *SERVER_URL = "http://YOUR_LAPTOP_IP:5000/api/distance";
// Retrieve the saved threshold settings
const char *THRESHOLD_URL = "http://YOUR_LAPTOP_IP:5000/api/threshold/blindcycle-01";
