# P1S Heat Control Dashboard

The Version 1 dashboard uses manually approved Firebase email and password accounts. Owners can pair ESP32 controllers, view their latest telemetry, and send heater, target, calibration, fault, and Monitor P1S commands. The device publishes its own result and heater state.

The controller uses outbound Firebase connections for telemetry and commands. Its hotspot serves Wi-Fi setup while disconnected and shows the pairing PIN after it joins Wi-Fi. Use **Change Wi-Fi network** from that page if pairing stalls.

After pairing, select the controller in the owner dashboard and choose **Configure printer**. Enter the printer's IPv4 address, serial number, and LAN access code. The browser encrypts the code for that controller and the controller decrypts and stores it locally. The dashboard displays **Applied** when the controller confirms the save. Leave the code blank to keep the saved code when editing settings for the same serial number.

## Telemetry and command timing

The controller sends one HTTPS `PUT` with the full status snapshot to
`devices/{deviceUid}/latest` about every 10 seconds while connected. Heating
faults, Monitor P1S hold or end reasons,
printer connection changes, and command session changes can trigger an earlier
update. The dashboard shows the no-print and recovery countdowns when applicable.
After 45 seconds without an update, it marks the reading **Stale** and labels
the relay value **Last reported on** or **Last reported off**.

The controller listens for commands on a separate live Realtime Database
connection. Commands expire 30 seconds after the dashboard queues them.
**Disable heat** takes priority. The controller sends each outcome in a separate
HTTPS `PUT` to `devices/{deviceUid}/results/{commandId}`. A successful result
upload triggers a fresh status snapshot. The two uploads can share one HTTPS
connection and retry independently. **Applied** means the controller
confirmed that it carried out the command.

With fresh telemetry, **Disable heat** remains available during **Readings only**.
The dashboard waits for the controller's confirmation. The request can be
delivered after a reconnect or reboot within its 30-second lifetime.

During the Version 1 rollout, enrolled pilot controllers keep publishing
telemetry and can receive **Disable heat**. The full dashboard controls become
available when the controller runs Version 1 firmware.

## Enrollment and recovery

A new controller appears in the dashboard after it saves its credentials and
confirms pairing. If the controller restarts before saving, use the new code on its setup page.
Claiming a code reserves an identity. The controller's first claimed poll
provisions it, and confirmation activates it. Provisional enrollments expire
24 hours after the code expires. New pairing requests clean up expired
provisional accounts in bounded batches.

The controller saves its recovery key before confirming its initial pairing.
Re-enrollment requires that key and the current owner's approval. The setup
page shows **USB enrollment recovery required** if the saved enrollment is
unreadable or recovery after revocation cannot verify the saved key. Reset
enrollment over USB to pair as a new controller.
[USB enrollment reset](../docs/ota-release-guide.md#reset-firebase-enrollment-over-usb)

If setup reports a disabled Firebase account, ask a Firebase administrator to
re-enable the controller's Auth user. The controller retries with its saved
enrollment and prompts for a new recovery code if Firebase rejects the saved token.

## Pair multiple boards

Use the same Firebase test project and an individual setup passphrase and enrollment
for each board. Keep enrolled flash backups with the board that created them.

Each board uses a `P1S-Heat-Setup-<board ID>` hotspot. Match its suffix to the
ID on the setup page. Enter that board's pairing code in the dashboard and use
the same ID to select it in **Controllers**. Pairing another board leaves the
current selection in place.

Stagger initial setup for larger batches. The pairing service accepts 12 code
claims per owner in five minutes and 20 code requests per IP in ten minutes.

Verify both boards together with unloaded relay contacts before commissioning
heating. [Two-board bench test](../docs/commissioning-checklist.md#two-board-firebase-pilot)

## Create a dashboard account

1. In the Firebase console, open **Authentication → Sign-in method** and enable **Email/Password**. [Firebase password authentication](https://firebase.google.com/docs/auth/web/password-auth)
2. Open **Authentication → Users → Add user** and enter the owner's email and password. Copy the Firebase UID shown for the account.
3. In the Realtime Database **Data** tab, set `owners/<uid>/enabled` to the boolean `true`. The dashboard requires this approval to view controllers, pair them, or send commands. Set it to `false` to remove dashboard access.

For projects using Identity Platform, the **User actions** setting can disable self-service signup for the entire Firebase project. [Identity Platform user self-service settings](https://docs.cloud.google.com/identity-platform/docs/concepts-manage-users#user_self-service)

## Run locally

Use Node.js 22.12 or later, JDK 21 or later, and the Firebase CLI on your PATH. On Windows, put the JDK's `bin` directory ahead of the Oracle Java launcher on PATH so the CLI can stop the database emulator between test runs. Run these commands from this directory.

```powershell
npm ci
npm --prefix functions ci
npm run emulators
```

Open the [Emulator Suite](http://127.0.0.1:4000) and add an email and password user in **Authentication**. Approve its UID under `owners/<uid>/enabled` in the `demo-p1s-heat-default-rtdb` database emulator. Sign in at the [local dashboard](http://127.0.0.1:5000).

## Verify

Run the test commands from this directory with the emulator ports available.

```powershell
npm test
npx playwright install chromium
npm run test:browser
```

The browser test signs in with a provisioned password account, pairs a simulated controller, and publishes telemetry using the ESP32's HTTP formats. It verifies desktop and mobile layouts and checks that a command result and the actual relay state update independently. On a machine with Edge installed, set `P1S_BROWSER_CHANNEL` to `msedge` before running the browser test to use that installation.

## Deploy to a Firebase test project

1. Set up a Blaze-enabled Firebase test project with a default Realtime Database and a Web app. Add the first owner as described above. Copy the Web app's public configuration into a local `.env` using `.env.example` as the template.
2. Give the Functions runtime service account access to the test Realtime Database, `firebaseauth.users.create` to provision controllers, `firebaseauth.users.get` to check token revocation, `firebaseauth.users.delete` to remove expired provisional accounts, and permission to sign Firebase custom tokens. [Firebase Authentication IAM permissions](https://firebase.google.com/docs/projects/iam/permissions#authentication) · [Firebase custom token setup](https://firebase.google.com/docs/auth/admin/create-custom-tokens)
3. Use the test project ID below to deploy the database rules, Functions, and dashboard. Firebase prints the permanent Hosting URL when the deploy finishes.

```powershell
$p1sFirebaseProject = '<test-project-id>'
npm run build
firebase deploy --project $p1sFirebaseProject --only database,functions,hosting
```

4. Deploy the Version 1 database rules, Functions, and dashboard before enrolling controllers. Build each ESP32 with the same project's database URL and Web API key. Set the firmware's pairing base URL to the permanent Hosting URL followed by `/api/pairing`. Flash the `build-bootstrap` output through the USB-to-UART adapter and follow the bench commissioning sequence with the relay contacts unloaded. [Firmware configuration](../docs/ota-release-guide.md#private-firebase-build) · [Direct USB flash](../docs/ota-release-guide.md#flash-over-usb) · [Commissioning checklist](../docs/commissioning-checklist.md)

The dashboard shows the controller's printer connection and Monitor P1S state.
Update the private firmware over USB. The public firmware paired with the
hosted dashboard supports signed updates while the controller is idle.
[Flash over USB](../docs/ota-release-guide.md#flash-over-usb) · [Dashboard updates](../docs/ota-release-guide.md#dashboard-behavior-and-recovery)
