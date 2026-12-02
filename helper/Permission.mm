#include "Permission.h"

#import <AVFoundation/AVFoundation.h>

MicrophoneAccess CheckMicrophoneAccess()
{
    switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
    case AVAuthorizationStatusAuthorized:
        return MicrophoneAccess::Granted;
    case AVAuthorizationStatusNotDetermined:
        return MicrophoneAccess::Undetermined;
    default:
        return MicrophoneAccess::Denied;
    }
}

void RequestMicrophoneAccess(void (^completion)(bool granted))
{
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio
                             completionHandler:^(BOOL granted) {
                               completion(granted);
                             }];
}
