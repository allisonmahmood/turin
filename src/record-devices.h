#pragma once

/// Prints the microphones and cameras a recording can use as one JSON object, for the
/// picker's record mode (listRecordDevices() reads it):
///   {"mics":[{"id","label"}], "cameras":[…], "defaultMic":id}
/// Ids are QAudioDevice/QCameraDevice ids, which the recorder finds them by.
int printRecordDevices(int argc, char **argv);
