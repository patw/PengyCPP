#pragma once
#include <QJsonArray>
#include <QString>

// Convert persisted chat messages into provider-safe messages. Local-only
// attachment refs are always removed; image bytes are included only for the
// configured number of most-recent user turns (0 means all turns).
//
// *timestamps* is the `timestamps_in_provider_view` setting: "off" strips the
// local `ts` metadata silently (the historical behaviour), "tools" renders
// `[YYYY-MM-DD HH:MM:SS] ` from it onto tool messages, "tools+user" also onto
// user messages. The stamp is a pure function of the stored `ts`, so the
// rendered view is byte-stable and cache-prefix-safe (design doc §2 I2).
QJsonArray messagesForProvider(const QJsonArray& persistedMessages,
                              int attachmentKeepTurns,
                              int maxDimension,
                              double maxMb,
                              int quality,
                              const QString& timestamps = "off");

// The render half on its own: stamp (per *timestamps*) and strip `ts` from
// every message. The turn loop calls this on its per-request rebuild, where
// the mid-turn tool messages carry a `ts` but never went through
// messagesForProvider. Same guardrails as messagesForProvider: assistant and
// system are never stamped, missing `ts` renders unchanged, already-stamped
// content is not stamped twice, non-string content is left alone.
QJsonArray renderMessageTimestamps(const QJsonArray& messages,
                                   const QString& timestamps);

// Replace tool-call arguments that are not valid JSON with a stable handle
// (character count, SHA-256, 160-character preview), keeping each call's
// id/type/name. Called by messagesForProvider: a stored, unparseable arguments
// string makes a strict engine reject the whole request, so it must never be
// replayed. The persisted transcript is not modified.
QJsonArray repairUnparseableArguments(const QJsonArray& messages);
