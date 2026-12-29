/** @fileoverview The microphones and cameras record mode offers, by their
 *  AVCaptureDevice ids. Listing them asks for no permission; recording does,
 *  the first time (src/macos/live-sources.mm). A kind the user has refused
 *  Turin is not offered, and the picker says so. */
#include "record-picker.hpp"

#import <AVFoundation/AVFoundation.h>

namespace {
QVector<RecordDevice> devicesOf(AVMediaType media, NSArray<AVCaptureDeviceType> *kinds) {
  QVector<RecordDevice> found;
  AVCaptureDeviceDiscoverySession *session = [AVCaptureDeviceDiscoverySession
      discoverySessionWithDeviceTypes:kinds
                            mediaType:media
                             position:AVCaptureDevicePositionUnspecified];
  for (AVCaptureDevice *device in session.devices)
    found.push_back({QString::fromNSString(device.uniqueID),
                     QString::fromNSString(device.localizedName)});
  return found;
}

/// The user said no, or an administrator did. Not yet asked is not refused.
bool refused(AVMediaType media) {
  const AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:media];
  return status == AVAuthorizationStatusDenied || status == AVAuthorizationStatusRestricted;
}
} // namespace

RecordDevices listRecordDevices() {
  @autoreleasepool {
    RecordDevices devices;
    const bool noMic = refused(AVMediaTypeAudio);
    const bool noCamera = refused(AVMediaTypeVideo);
    if (!noMic) {
      devices.mics = devicesOf(AVMediaTypeAudio, @[ AVCaptureDeviceTypeMicrophone ]);
      if (AVCaptureDevice *chosen = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio])
        devices.defaultMic = QString::fromNSString(chosen.uniqueID);
    }
    if (!noCamera)
      devices.cameras = devicesOf(AVMediaTypeVideo, @[
        AVCaptureDeviceTypeBuiltInWideAngleCamera, AVCaptureDeviceTypeExternal,
        AVCaptureDeviceTypeContinuityCamera, AVCaptureDeviceTypeDeskViewCamera
      ]);
    if (noMic || noCamera)
      devices.error =
          QStringLiteral("System Settings > Privacy & Security keeps the %1 from Turin")
              .arg(noMic && noCamera ? QStringLiteral("microphone and camera")
                   : noMic           ? QStringLiteral("microphone")
                                     : QStringLiteral("camera"));
    return devices;
  }
}
