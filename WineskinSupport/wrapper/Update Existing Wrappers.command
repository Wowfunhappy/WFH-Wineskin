#!/bin/bash

# WINESKIN: part of WFH Wineskin, not of Wine.
#
# Update wrappers made from WFH Wineskin.app to the engine and launcher of this build, preserving each
# wrapper's Windows environment, settings, name and icon. Every wrapper carries its own engine; this
# replaces that copy, then has Wine update the wrapper's prefix, which refreshes the files a prefix
# takes from its engine (the visual style, registry defaults, and the system modules, for which the
# prefix keeps small files that stand for the engine's instead of copies).
#
#   Update Existing Wrappers.command                        choose wrappers in a dialog
#   Update Existing Wrappers.command A.app B.app ...        update the named wrappers
#   Update Existing Wrappers.command --update-apps-folder   update every wrapper in /Applications
#
# The wrappers are updated eight at a time.

set -e
cd "`dirname "$0"`"

template_app="../../build/WFH Wineskin.app"
template_contents="$template_app/Contents"

if [ ! -x "$template_contents/MacOS/Wineskin" ] ||
   [ ! -x "$template_contents/Resources/Engine/bin/wine" ]
then
	echo "Error: Build WFH Wineskin.app (build.sh, then wrapper/build-wrapper.sh) before updating existing wrappers."
	exit 1
fi

selected_apps=()
interactive_mode=false

# alert <title> [message] [critical]: an alert whose text reaches AppleScript as arguments, so names
# with quotes in them show as they are.
alert()
{
	osascript -e 'on run argv' \
	          -e 'if item 3 of argv is "critical" then' \
	          -e 'display alert (item 1 of argv) message (item 2 of argv) as critical' \
	          -e 'else' \
	          -e 'display alert (item 1 of argv) message (item 2 of argv)' \
	          -e 'end if' \
	          -e 'end run' "$1" "${2:-}" "${3:-}" > /dev/null
}

if [ "$1" = "--update-apps-folder" ]
then
	for app in /Applications/*.app
	do
		if [ -f "$app/Contents/SharedSupport/Wineskin.plist" ]
		then
			selected_apps+=("$app")
		fi
	done
elif [ $# -gt 0 ]
then
	for app in "$@"
	do
		selected_apps+=("$app")
	done
else
	interactive_mode=true
	input_apps=$(osascript <<'APPLESCRIPT'
tell application "System Events"
	activate
	-- the dialog waits for the user as long as it takes, past the two-minute AppleScript reply timeout
	with timeout of 86400 seconds
		set chosenFiles to choose file of type {"com.apple.application-bundle"} with multiple selections allowed with prompt "Select wrappers to update"
	end timeout
end tell
-- the paths are made outside System Events, whose connection can be gone once a long-open dialog closes (-609)
set posixPaths to ""
repeat with aFile in chosenFiles
	set posixPaths to posixPaths & POSIX path of aFile & linefeed
end repeat
if posixPaths is not "" then
	return text 1 thru -2 of posixPaths
else
	return ""
end if
APPLESCRIPT
)
	while IFS= read -r app
	do
		if [ -n "$app" ]
		then
			selected_apps+=("$app")
		fi
	done <<< "$input_apps"
fi

if [ ${#selected_apps[@]} -eq 0 ]
then
	exit 1
fi

updated_apps=()
invalid_apps=()
failed_apps=()
# What belongs to the wrapper rather than to the template: the Windows environment, settings and
# logs; the icon made from its program; and Info.plist, which carries its name and identifier.
user_items=(
	"SharedSupport"
	"Resources/Wineskin.icns"
	"Info.plist"
)

template_path=$(cd "$template_app" && pwd -P)

# update_wrapper <app>: updates one wrapper. Returns 2 for an app that is not a wrapper; a command
# that fails ends it with that command's status (it runs in a subshell under set -e).
update_wrapper()
{
	local input_app="$1" input_path app_contents prefix engine exclude_options item name identifier

	if [ ! -d "$input_app/Contents" ]
	then
		return 2
	fi

	input_path=$(cd "$input_app" && pwd -P)
	app_contents="$input_path/Contents"
	if [ "$input_path" = "$template_path" ] ||
	   [ ! -x "$app_contents/MacOS/Wineskin" ] ||
	   [ ! -f "$app_contents/Info.plist" ] ||
	   [ ! -f "$app_contents/SharedSupport/Wineskin.plist" ]
	then
		return 2
	fi

	prefix="$app_contents/SharedSupport"
	engine="$app_contents/Resources/Engine"

	# Nothing of the wrapper may be running while its engine is replaced.
	if [ -f "$prefix/system.reg" ] && [ -x "$engine/bin/wineserver" ]
	then
		WINEPREFIX="$prefix" "$engine/bin/wineserver" -k 2>/dev/null || true
		WINEPREFIX="$prefix" "$engine/bin/wineserver" -w 2>/dev/null || true
	fi

	# An engine that is a link to another one becomes the wrapper's own copy.
	if [ -L "$engine" ]
	then
		rm "$engine"
	fi

	exclude_options=()
	for item in "${user_items[@]}"
	do
		exclude_options+=("--exclude=/$item")
	done

	# By contents (-c): a packed file keeps the modification time of what it holds, and packed against
	# another dictionary it can have the same size too.
	rsync -a -c --delete "${exclude_options[@]}" "$template_contents/" "$app_contents/"

	# Info.plist is the template's with the wrapper's own name and identifier (a wrapper with no
	# program has none; the wrapper sets it from its program at its next launch).
	name=$(/usr/libexec/PlistBuddy -c "Print :CFBundleName" "$app_contents/Info.plist")
	identifier=$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$app_contents/Info.plist" 2>/dev/null || true)
	cp "$template_contents/Info.plist" "$app_contents/Info.plist"
	# plutil takes the values as they are; PlistBuddy's command parser stops at quotes (Baldur's Gate).
	plutil -replace CFBundleName -string "$name" "$app_contents/Info.plist"
	if [ -n "$identifier" ]
	then
		plutil -replace CFBundleIdentifier -string "$identifier" "$app_contents/Info.plist"
	fi

	if [ -f "$prefix/system.reg" ]
	then
		# Through the wrapper's launcher, so that Wine's processes run as the wrapper's with its
		# environment. --restart: the update is not a logon, so the programs that start at logon (the
		# Run keys, the Startup folder) are not started; one would keep the wrapper running.
		WINEDEBUG=-all "$app_contents/MacOS/Wineskin" --install wineboot --update --restart
		WINEPREFIX="$prefix" "$engine/bin/wineserver" -w

		# The update installs the engine's Mono, whose installer records the folder it installed
		# from: the wrapper's engine, which for a wrapper below the home folder names its user. The
		# saved registry names that engine by its path in /Applications instead, as
		# build-wrapper.sh writes the blank wrapper's.
		case "$input_path" in
		"$HOME"/*)
			/usr/bin/python - "$prefix" "$input_path" <<'PYTHON'
import os, sys
prefix, app = sys.argv[1], sys.argv[2]
engine = '\\\\Contents\\\\Resources\\\\Engine\\\\'
here = 'Z:' + app.replace('/', '\\\\') + engine
there = 'Z:\\\\Applications\\\\' + os.path.basename(app) + engine
for name in ('system.reg', 'user.reg'):
    path = os.path.join(prefix, name)
    with open(path, 'rb') as f:
        data = f.read()
    if here not in data:
        continue
    with open(path + '.tmp', 'wb') as f:
        f.write(data.replace(here, there))
    os.rename(path + '.tmp', path)
PYTHON
			;;
		esac
	fi

	touch "$app_contents/Resources/Wineskin.icns"
	touch "$input_path"
}

# Eight wrappers are updated at a time. One update has about 650 files open and runs about 25
# processes at its peak (Wine's own, while it updates the prefix); OS X 10.9 lets the whole system
# have 12288 open files and one user 709 processes, and past either no program can open a file or
# start another. Seventeen at a time ran the system out of files.
max_jobs=8

work=$(mktemp -d "${TMPDIR:-/tmp}/wineskin-update.XXXXXX")
for i in "${!selected_apps[@]}"
do
	while [ "$(jobs -r | wc -l)" -ge $max_jobs ]
	do
		sleep 0.2
	done
	(
		# set -e holds in the inner subshell only when its failure is not itself tested
		set +e
		( set -e; update_wrapper "${selected_apps[$i]}" ) > "$work/$i.log" 2>&1
		echo $? > "$work/$i.status"
	) &
done
wait

for i in "${!selected_apps[@]}"
do
	app_name=$(basename "${selected_apps[$i]}")
	[ "$interactive_mode" = true ] || cat "$work/$i.log"
	case "$(cat "$work/$i.status" 2>/dev/null)" in
	0) updated_apps+=("$app_name") ;;
	2) invalid_apps+=("$app_name") ;;
	*) failed_apps+=("$app_name") ;;
	esac
done
rm -rf "$work"

if [ "$interactive_mode" = true ]
then
	if [ ${#invalid_apps[@]} -eq 1 ]
	then
		alert "${invalid_apps[0]} was not modified because it is not a WFH Wineskin wrapper." "" critical
	elif [ ${#invalid_apps[@]} -gt 1 ]
	then
		alert "These apps were not modified because they are not WFH Wineskin wrappers:" "$(printf "%s\n" "${invalid_apps[@]}")" critical
	fi

	if [ ${#failed_apps[@]} -eq 1 ]
	then
		alert "${failed_apps[0]} could not be updated." "A step of the update failed. Run this script from Terminal with the wrapper as its argument to see why." critical
	elif [ ${#failed_apps[@]} -gt 1 ]
	then
		alert "These wrappers could not be updated:" "$(printf "%s\n" "${failed_apps[@]}")
A step of the update failed. Run this script from Terminal with a wrapper as its argument to see why." critical
	fi

	if [ ${#updated_apps[@]} -eq 1 ]
	then
		alert "${updated_apps[0]} updated successfully."
	elif [ ${#updated_apps[@]} -gt 1 ]
	then
		alert "Wrappers updated successfully:" "$(printf "%s\n" "${updated_apps[@]}")"
	fi
else
	if [ ${#updated_apps[@]} -gt 0 ]
	then
		printf "Updated: %s\n" "${updated_apps[@]}"
	fi
	if [ ${#invalid_apps[@]} -gt 0 ]
	then
		printf "Skipped: %s\n" "${invalid_apps[@]}"
	fi
	if [ ${#failed_apps[@]} -gt 0 ]
	then
		printf "Failed: %s\n" "${failed_apps[@]}"
	fi
fi

[ ${#failed_apps[@]} -eq 0 ]
