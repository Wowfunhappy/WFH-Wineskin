# App profiles

Settings for one program, applied by the wrapper's launcher when it starts that program
(`wrapper/src/profiles.m` has the format and how each key is applied). `stage-engine.sh` installs the
`.plist` files of this folder into the engine (`Engine/share/wineskin/profiles`), so each wrapper carries
the profiles of its own engine.

A profile is only for behaviour that is inherently about one program, where nothing general makes
sense. It is never a way to work around a bug: a bug is fixed in Wine. Every profile says what it is
for (`Purpose`), why nothing general does it (`WhyNotGeneric`), when it can be deleted (`DeleteWhen`)
and which test shows it is still needed (`Test`); a profile without them is not applied.

A wrapper's `Wineskin.plist` can turn a shipped profile off (`DisabledProfiles`, a list of names) and
hold profiles of its own in the same format (`LocalProfiles`, a list), which can later move here.
The run log (`Logs/Last Run.log`) says which profiles applied.

No profiles are shipped yet.
