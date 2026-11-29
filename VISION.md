# Vision

Whisperlet exists so you can dictate into any app on your own machine
without your voice leaving it. Press a shortcut, talk, press it again, and
the words are typed into whatever had focus: a chat box, an editor, a
terminal.

## Who it is for

People on Windows or macOS who would rather talk than type, in whatever app
they happen to be using, and who want transcription to run on their own
computer. It should be usable on an ordinary laptop: the default model
(Base) is a 148 MB download, and the larger ones trade speed for accuracy
when the user wants that.

## Principles

- **Local.** Audio is recorded, cleaned up and transcribed on the machine
  with whisper.cpp, and transcripts are kept in the app data directory. The
  network is used for two things only: downloading a model the user picked
  (checked against a pinned SHA256 before it is loaded) and looking for a
  new release when the user presses "Check for Updates".
- **Type where the user is, and leave their clipboard alone.** Text is sent
  as keystrokes to the focused app. The clipboard is only a fallback when
  macOS has not granted Accessibility permission, so the text is never lost.
- **Never type what the user did not say.** Whisper narrates silence and
  noise with tags and stock phrases. Typing into someone else's document is
  the costly failure, so typing nothing (and saying so) is the right
  default. Stock phrases on silence still get through today; that is
  tracked in [#58](https://github.com/AshiqIqbal1/Whisperlet/issues/58).
- **Never lose the user's words.** History is saved atomically, closing the
  window mid-job lets a just-stopped recording finish and save, and Clear
  all asks before deleting everything.
- **No knobs to tune.** Recording quality drives accuracy, so every take is
  conditioned automatically (filtering, noise reduction, gain, silence
  trimming) with nothing for the user to calibrate.
- **Say what happened.** A failure shows a reason, not a blank status or a
  false "done". A failed transcription can still show a blank or stale
  message today; that is tracked in
  [#63](https://github.com/AshiqIqbal1/Whisperlet/issues/63), with a fix
  pending.
- **One tree, two platforms.** C++17 and Qt 6, with per-OS code kept in
  `src/platform`. CI builds every code change on both Windows and macOS.

## What it will do

- Dictate into the focused app from a global shortcut, either a key
  combination or a single tap of a modifier key.
- Transcribe a recording made in the window, or an audio file dropped on it.
- Keep a searchable transcript history between sessions, and keep the
  recordings only when asked to, for replay and re-running through another
  model.
- Offer a range of whisper.cpp models, downloaded on demand.
- Use the GPU where it is available (Metal, Vulkan) and fall back to the CPU.
- Stay usable from the keyboard and with a screen reader.
- Ship a build for Windows x64 and macOS on Apple silicon every week.

Linux is not supported today; it is an open request in
[#42](https://github.com/AshiqIqbal1/Whisperlet/issues/42).

## What it will not do

- Send audio off the machine, or offer cloud transcription.
- Type by pasting through the clipboard.
- Download or install updates on its own. The update check only points at
  the releases page.
- Load a model it has not verified.
- Ask the user to tune the audio chain by hand.

## Does a change fit?

A change that fits can answer yes to each of these:

1. Do the audio and its transcript stay on the machine?
2. Does it help get the right words into the app the user was in, or keep
   them safe once they exist?
3. Does it keep Windows and macOS working alike?
4. Does it avoid adding a recording or audio conditioning setting the app
   could decide for itself?
5. If it fails, will the user find out?

If one of them is a no, the change probably does not fit Whisperlet as it
stands.
