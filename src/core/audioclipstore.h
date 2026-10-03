#ifndef AUDIOCLIPSTORE_H
#define AUDIOCLIPSTORE_H

#include <QSet>
#include <QString>
#include <vector>

// Keeps the recorded audio for each transcript as a 16kHz mono PCM16 WAV in
// <AppLocalDataLocation>/audio/<id>.wav — that's what makes the play and
// re-transcribe buttons on a card possible after the fact.
namespace AudioClipStore {

QString path(const QString &id);
bool exists(const QString &id);

// samples: mono float32 in [-1,1] at `rate` Hz. Clips are stored at the
// mic's native rate so playback sounds like real audio, not a phone call.
// Atomic: returns false, and leaves no partial clip, if any write failed.
bool save(const QString &id, const std::vector<float> &samples, int rate);

// Inverse of save(). Empty vector if the file is missing/corrupt.
// `rateOut` receives the clip's sample rate when non-null.
std::vector<float> load(const QString &id, int *rateOut = nullptr);

void remove(const QString &id);

// Deletes every stored clip, including ones no transcript points at any
// more (a failed take, or a clip left behind by an older version).
void removeAll();

// Deletes every stored clip whose id is not in keepIds.
void removeAllExcept(const QSet<QString> &keepIds);

} // namespace AudioClipStore

#endif // AUDIOCLIPSTORE_H
