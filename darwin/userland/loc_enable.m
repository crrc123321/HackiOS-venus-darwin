// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
#import <CoreLocation/CoreLocation.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <unistd.h>

@interface CLLocationManager (Private)
+ (void)setLocationServicesEnabled:(BOOL)enabled;
@end

static NSString *const kSentinelPath = @"/private/var/mobile/Library/Preferences/.darwin_loc_enabled";

int
main(void)
{
	@autoreleasepool {
		NSFileManager *fm = [NSFileManager defaultManager];

		if ([fm fileExistsAtPath:kSentinelPath]) {
			return 0;
		}
		if (![CLLocationManager respondsToSelector:@selector(setLocationServicesEnabled:)]) {
			fprintf(stderr, "loc_enable: CLLocationManager setLocationServicesEnabled: unavailable\n");
			return 1;
		}
		[CLLocationManager setLocationServicesEnabled:YES];
		printf("loc_enable: enabled Location Services\n");
		fflush(stdout);

		NSError *err = nil;
		NSString *dir = [kSentinelPath stringByDeletingLastPathComponent];
		[fm createDirectoryAtPath:dir withIntermediateDirectories:YES attributes:nil error:nil];
		if (![@"" writeToFile:kSentinelPath atomically:YES encoding:NSUTF8StringEncoding error:&err]) {
			fprintf(stderr, "loc_enable: sentinel write failed: %s\n",
			    err ? err.localizedDescription.UTF8String : "unknown");
		}
		return 0;
	}
}
