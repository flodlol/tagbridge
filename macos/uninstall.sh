#!/bin/sh
# Removes the agent. Finder tags and folder looks stay; synced data stays in OneDrive.
launchctl bootout "gui/$(id -u)/app.tagbridge.agent" 2>/dev/null || true
rm -f "$HOME/Library/LaunchAgents/app.tagbridge.agent.plist"
rm -rf "$HOME/Library/Application Support/Tagbridge"
echo "Tagbridge removed."
