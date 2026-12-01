#!/bin/sh
# Builds and installs the Tagbridge agent for the current user (no admin).
set -e
cd "$(dirname "$0")"
DIR="$HOME/Library/Application Support/Tagbridge"
PLIST="$HOME/Library/LaunchAgents/app.tagbridge.agent.plist"
mkdir -p "$DIR" "$HOME/Library/LaunchAgents"
swiftc -O -o "$DIR/tagbridge" tagbridge.swift
cat > "$PLIST" <<P
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>Label</key><string>app.tagbridge.agent</string>
  <key>ProgramArguments</key><array><string>$DIR/tagbridge</string></array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><dict><key>SuccessfulExit</key><false/></dict>
  <key>ProcessType</key><string>Background</string>
  <key>LowPriorityIO</key><true/>
  <key>Nice</key><integer>10</integer>
  <key>StandardErrorPath</key><string>$DIR/agent.log</string>
</dict></plist>
P
launchctl bootout "gui/$(id -u)/app.tagbridge.agent" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$PLIST"
echo "Tagbridge installed. If macOS asks whether it may access OneDrive files, allow it."
