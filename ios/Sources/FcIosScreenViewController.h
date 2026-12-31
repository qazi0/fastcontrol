#ifndef FASTCONTROL_IOS_SCREEN_VIEW_CONTROLLER_H
#define FASTCONTROL_IOS_SCREEN_VIEW_CONTROLLER_H

#import <UIKit/UIKit.h>

typedef void (^FcIosScreenStateCallback)(BOOL covered, NSString *phase, NSString *errorMessage);

@interface FcIosScreenLaunchConfig : NSObject
@property(nonatomic, copy) NSString *serverId;
@property(nonatomic, copy) NSString *baseUrl;
@property(nonatomic, copy) NSString *token;
@property(nonatomic, copy) NSString *tlsPin;
@property(nonatomic, copy) NSString *hostName;
@property(nonatomic, copy) NSString *hostPlatform;
@property(nonatomic, copy) NSString *dataDir;
@property(nonatomic, assign) BOOL trackpadMode;
@property(nonatomic, assign) BOOL syncClipboard;
@property(nonatomic, assign) BOOL streamAudio;
@end

@interface FcIosScreenViewController : UIViewController
- (instancetype)initWithConfig:(FcIosScreenLaunchConfig *)config
                 stateCallback:(FcIosScreenStateCallback)callback;
- (void)closeViewer;
@end

#endif /* FASTCONTROL_IOS_SCREEN_VIEW_CONTROLLER_H */
