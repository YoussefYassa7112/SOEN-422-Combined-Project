# SOEN422: README

Students: Tristan Girardi 4027223, Youssef Yassa 40265083

## RideGuard

RideGuard is a crash detection system intended for bikes and e-scooters. It
solves a very important problem of safety where if someone crashes with their
bike, then the device would detect a g-force threshold of impact to determine if
it was a crash or just a regular bump. In the case where it’s a crash, if the
rider clicks the button that means that they are ok and that it was a false
alarm. However, if the rider is still after a big bump and does not click the
button, then it would send a telegram text alert to a guardian or authority that
indicates that the rider crashed.

The device would detect the g-force from the accelerometer, and then it would
display it on the online platform for live g-force monitoring (uplink). Also
from the platform, an observer/rider can change the minimum g-force threshold
that is required to start investigating if it was a bump or a crash (downlink).

The device is made of 4 simple components, esp32, accelerometer, buzzer, and a
button.

## BlindCycle

BlindCycle is a device that gives awareness to cyclists on the road with the
goal of ensuring their safety when cycling with other vehicles. Road accidents
are extremely common and statistics show that accidents from the back and from
the sides during turns like intersections are the most common.

The device is an ESP32 connected to a backend server using hotspot (WIFI) that
measures distances using 2 distance sensors and sends those measurements to the
backend server (uplink) on flask. The backend server then takes these
measurements and calculates and classifies the imminent risk the cyclist is in:
safe, warning or critical. It also allows the user to send the ESP32 its new
thresholds by allowing cyclists to modify what distance is considered a danger
to them. Once the backend sends back down (downlink) the classified risk, the
ESP32 sends an alert to the cyclist using a buzzer that has a pattern for each
type of risk (no sound for safe, slow beep for errors, medium beep for warning
and rapid beeps for critical). Finally, the device communicates with the
RideGuard device using ESP-NOW that uses each board’s WIFI hardware. This allows
BlindCyle to send data to RideGuard so that RideGuard can display messages such
as the left sensor and right sensor distance, as well as the risk
classification. I also receive RideGuard’s messages and display them on
BlindCyle’s oled screen.