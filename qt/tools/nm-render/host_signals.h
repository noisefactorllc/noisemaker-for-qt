#pragma once

// Host signal inputs (audio waveform/spectrum and MIDI notes/clock) for
// nm-render (--audio-state, --midi-state, and batch manifest audioState /
// midiState). Both the reference golden minters and nm-render read the same
// sidecar JSON fixture files (<name>.audio.json, <name>.midi.json) and feed
// them through each engine's real AudioState / MidiState path.

#include "../../noisemaker/runtime/audio_state.h"
#include "../../noisemaker/runtime/backend.h"
#include "../../noisemaker/runtime/midi_state.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <cmath>
#include <stdexcept>

namespace nm {

inline QJsonObject readSignalJsonObject(const QString& kind, const QString& path) {
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        throw std::runtime_error(("cannot open " + kind + " fixture '" + path + "'").toStdString());
    }
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(file.readAll(), &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        throw std::runtime_error(
            ("invalid " + kind + " fixture '" + path + "' (expected JSON object)").toStdString());
    }
    return doc.object();
}

inline void loadHostAudio(Backend& backend, const QString& path) {
    if (path.isEmpty()) return;
    const QJsonObject obj = readSignalJsonObject(QStringLiteral("audio state"), path);
    AudioState audio;
    auto copyArray = [&](const char* key, std::array<float, 128>& dst) {
        if (!obj.contains(QLatin1String(key))) return;
        const QJsonValue val = obj.value(QLatin1String(key));
        if (!val.isArray()) {
            throw std::runtime_error(std::string("audio state '") + key + "' must be an array");
        }
        const QJsonArray arr = val.toArray();
        if (arr.size() > static_cast<qsizetype>(dst.size())) {
            throw std::runtime_error(std::string("audio state '") + key + "' exceeds 128 entries");
        }
        for (qsizetype i = 0; i < arr.size(); ++i) {
            if (!arr.at(i).isDouble()) {
                throw std::runtime_error(std::string("audio state '") + key + "' contains a non-number");
            }
            const double sample = arr.at(i).toDouble();
            if (!std::isfinite(sample)) {
                throw std::runtime_error(std::string("audio state '") + key + "' contains a non-finite number");
            }
            dst[static_cast<size_t>(i)] = static_cast<float>(sample);
        }
    };
    copyArray("waveform", audio.waveform);
    copyArray("spectrum", audio.spectrum);
    backend.setAudioState(audio.snapshot());
}

inline void loadHostMidi(Backend& backend, const QString& path) {
    if (path.isEmpty()) return;
    const QJsonObject obj = readSignalJsonObject(QStringLiteral("midi state"), path);
    MidiState midi;
    if (obj.contains(QStringLiteral("notes"))) {
        const QJsonValue notesVal = obj.value(QStringLiteral("notes"));
        if (!notesVal.isArray()) {
            throw std::runtime_error("midi state 'notes' must be an array");
        }
        for (const QJsonValue& noteVal : notesVal.toArray()) {
            if (!noteVal.isObject()) {
                throw std::runtime_error("midi state note entry must be an object");
            }
            const QJsonObject note = noteVal.toObject();
            const int channel = note.value(QStringLiteral("channel")).toInt(-1);
            const int key = note.value(QStringLiteral("key")).toInt(-1);
            const int velocity = note.value(QStringLiteral("velocity")).toInt(-1);
            if (channel < 1 || channel > 16 || key < 0 || key > 127 || velocity < 1 || velocity > 127) {
                throw std::runtime_error("midi state note entry out of range");
            }
            const quint8 on[3] = {
                static_cast<quint8>(0x90 | (channel - 1)),
                static_cast<quint8>(key),
                static_cast<quint8>(velocity),
            };
            midi.handleMessage(on, 3, nullptr, 0.0);
        }
    }
    if (obj.contains(QStringLiteral("clockCount"))) {
        const QJsonValue ccVal = obj.value(QStringLiteral("clockCount"));
        const int clockCount = ccVal.isDouble() ? ccVal.toInt(-1) : -1;
        if (clockCount < 0) {
            throw std::runtime_error("midi state 'clockCount' must be a non-negative integer");
        }
        const quint8 clockByte = 0xF8;
        for (int i = 0; i < clockCount; ++i) {
            midi.handleMessage(&clockByte, 1, nullptr, 0.0);
        }
    }
    backend.setMidiState(midi.snapshot());
}

} // namespace nm
