# Security Policy

Dibs is a remote-control tool by design: whoever holds the access token can run commands as your user. Please read the [Security section of the README](README.md#security) before exposing it beyond `127.0.0.1`.

## Reporting a vulnerability

Please report security problems privately, not in a public issue:

1. Open the **Security** tab of this repository and choose **Report a vulnerability**.
2. Include the version (`./dibs --help` prints it), your platform (Termux or Linux), and steps to reproduce.

**Never include a real MCP URL, access token, ngrok authtoken or tunnel token in a report.** If you ever pasted one anywhere public, rotate it first (`./dibs --reset-token`, or revoke the tunnel token in its dashboard).

## Supported versions

Only the latest release on `main` receives fixes.

## Out of scope

- Anything that requires an attacker to already hold a valid token (that grants full access by design).
- The safety guard refusing or allowing a specific shell command: it is a seatbelt, not a sandbox.
- Extensions you compile yourself: they run inside the Dibs process with full privileges.
