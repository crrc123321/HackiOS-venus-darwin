// SPDX-License-Identifier: LicenseRef-MITNC-1.1
// Rights-Reserved: TDM reserved under EU 2019/790 Art. 4(3), subject to LICENSES/other/MITNC-1.1
/*
 * stage_sysapps: one-time boot helper that stages removable Apple system apps from /Applications
 * into /private/var/containers/Bundle/Application with MobileContainerManager metadata (gated on
 * .darwin_staged_apps_v1) and clears stale LaunchServices .csstore caches once so lsd rebuilds
 * cleanly against the persistent Data volume.
 */
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static NSString *const kAppsDir = @"/Applications";
static NSString *const kPlaceholdersDir = @"/System/Library/AppPlaceholders";
static NSString *const kBundlesDir = @"/private/var/containers/Bundle/Application";
static NSString *const kMetaFile = @".com.apple.mobile_container_manager.metadata.plist";
static NSString *const kSentinelPath = @"/private/var/mobile/Library/MobileInstallation/.darwin_staged_apps_v1";
static NSString *const kLSClearedSentinel = @"/private/var/mobile/Library/MobileInstallation/.darwin_ls_cleared_v4";

static void
clearStaleLaunchServicesCaches(NSFileManager *fm)
{
	if ([fm fileExistsAtPath:kLSClearedSentinel]) {
		return;
	}
	NSArray<NSString *> *parents = @[
		@"/private/var/mobile/Containers/Data/InternalDaemon",
		@"/private/var/containers/Data/InternalDaemon",
		@"/private/var/containers/Data/System",
	];
	int removed = 0;
	for (NSString *parent in parents) {
		NSArray<NSString *> *dirs = [fm contentsOfDirectoryAtPath:parent error:nil];
		for (NSString *dir in dirs) {
			NSString *cachesDir = [[parent stringByAppendingPathComponent:dir]
			    stringByAppendingPathComponent:@"Library/Caches"];
			NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:cachesDir error:nil];
			for (NSString *name in items) {
				NSString *base = [name hasPrefix:@"SystemDataOnly-"]
				    ? [name substringFromIndex:[@"SystemDataOnly-" length]] : name;
				if ([base hasPrefix:@"com.apple.LaunchServices-"] &&
				    [base hasSuffix:@".csstore"]) {
					NSString *path = [cachesDir stringByAppendingPathComponent:name];
					if ([fm removeItemAtPath:path error:nil]) {
						removed++;
						printf("stage_sysapps: removed %s\n", path.UTF8String);
					}
				}
			}
		}
	}
	NSString *instPlist = @"/private/var/mobile/Library/Caches/com.apple.mobile.installation.plist";
	if ([fm removeItemAtPath:instPlist error:nil]) {
		removed++;
		printf("stage_sysapps: removed %s\n", instPlist.UTF8String);
	}
	printf("stage_sysapps: cleared stale LaunchServices caches (%d files)\n", removed);
	fflush(stdout);
	NSString *sentinelDir = [kLSClearedSentinel stringByDeletingLastPathComponent];
	[fm createDirectoryAtPath:sentinelDir withIntermediateDirectories:YES attributes:nil error:nil];
	[@"" writeToFile:kLSClearedSentinel atomically:YES encoding:NSUTF8StringEncoding error:nil];
}

static NSMutableSet<NSString *> *
loadExistingBundleIDs(NSFileManager *fm)
{
	NSMutableSet<NSString *> *ids = [NSMutableSet set];
	NSArray<NSString *> *entries = [fm contentsOfDirectoryAtPath:kBundlesDir error:nil];
	for (NSString *entry in entries) {
		NSString *metaPath = [[kBundlesDir stringByAppendingPathComponent:entry]
		    stringByAppendingPathComponent:kMetaFile];
		NSData *data = [NSData dataWithContentsOfFile:metaPath];
		if (!data) {
			continue;
		}
		id obj = [NSPropertyListSerialization propertyListWithData:data
		    options:NSPropertyListImmutable format:NULL error:nil];
		if ([obj isKindOfClass:[NSDictionary class]]) {
			id ident = ((NSDictionary *)obj)[@"MCMMetadataIdentifier"];
			if ([ident isKindOfClass:[NSString class]]) {
				[ids addObject:(NSString *)ident];
			}
		}
	}
	return ids;
}

int
main(void)
{
	@autoreleasepool {
		NSFileManager *fm = [NSFileManager defaultManager];
		NSError *err = nil;

		NSArray<NSString *> *phItems = [fm contentsOfDirectoryAtPath:kPlaceholdersDir error:&err];
		if (!phItems) {
			fprintf(stderr, "stage_sysapps: list %s failed: %s\n",
			    kPlaceholdersDir.UTF8String, err ? err.localizedDescription.UTF8String : "unknown");
			return 1;
		}
		NSMutableSet<NSString *> *removable = [NSMutableSet set];
		for (NSString *name in phItems) {
			if ([name hasSuffix:@".app"]) {
				[removable addObject:name];
			}
		}

		/* Step A (once per Data volume): copy removable apps from /Applications into bundle containers. */
		if (![fm fileExistsAtPath:kSentinelPath]) {
			if (![fm createDirectoryAtPath:kBundlesDir withIntermediateDirectories:YES
			    attributes:nil error:&err]) {
				fprintf(stderr, "stage_sysapps: mkdir %s failed: %s\n",
				    kBundlesDir.UTF8String, err ? err.localizedDescription.UTF8String : "unknown");
				return 1;
			}
			NSMutableSet<NSString *> *existing = loadExistingBundleIDs(fm);
			int staged = 0, skipped = 0, failed = 0;
			for (NSString *name in removable) {
				NSString *src = [kAppsDir stringByAppendingPathComponent:name];
				BOOL isDir = NO;
				if (![fm fileExistsAtPath:src isDirectory:&isDir] || !isDir) {
					continue;
				}
				NSString *infoPath = [src stringByAppendingPathComponent:@"Info.plist"];
				NSData *infoData = [NSData dataWithContentsOfFile:infoPath];
				id infoObj = infoData ? [NSPropertyListSerialization propertyListWithData:infoData
				    options:NSPropertyListImmutable format:NULL error:nil] : nil;
				NSString *bundleID = [infoObj isKindOfClass:[NSDictionary class]]
				    ? ((NSDictionary *)infoObj)[@"CFBundleIdentifier"] : nil;
				if (![bundleID isKindOfClass:[NSString class]] || bundleID.length == 0) {
					fprintf(stderr, "stage_sysapps: skip %s (no CFBundleIdentifier)\n", name.UTF8String);
					failed++;
					continue;
				}
				if ([existing containsObject:bundleID]) {
					skipped++;
					continue;
				}
				NSString *uuid = [[NSUUID UUID] UUIDString];
				NSString *containerDir = [kBundlesDir stringByAppendingPathComponent:uuid];
				if (![fm createDirectoryAtPath:containerDir withIntermediateDirectories:NO
				    attributes:nil error:&err]) {
					fprintf(stderr, "stage_sysapps: mkdir %s failed: %s\n",
					    containerDir.UTF8String, err ? err.localizedDescription.UTF8String : "unknown");
					failed++;
					continue;
				}
				NSDictionary *meta = @{
					@"MCMMetadataActiveDPClass": @(-1),
					@"MCMMetadataContentClass": @(1),
					@"MCMMetadataCreator": @"com.apple.mobile.installd",
					@"MCMMetadataIdentifier": bundleID,
					@"MCMMetadataInfo": @{
						@"com.apple.MobileInstallation.ContentProtectionClass": @(-1),
					},
					@"MCMMetadataOwnership": @{
						@"gid": @(33),
						@"mode": @"u+rwx,g+rx,o+rx",
						@"uid": @(33),
						@"version": @(1),
					},
					@"MCMMetadataSchemaVersion": @(1),
					@"MCMMetadataUUID": uuid,
					@"MCMMetadataVersion": @(11),
				};
				NSData *metaData = [NSPropertyListSerialization dataWithPropertyList:meta
				    format:NSPropertyListBinaryFormat_v1_0 options:0 error:&err];
				NSString *metaPath = [containerDir stringByAppendingPathComponent:kMetaFile];
				if (!metaData || ![metaData writeToFile:metaPath options:NSDataWritingAtomic error:&err]) {
					fprintf(stderr, "stage_sysapps: write metadata for %s failed: %s\n",
					    bundleID.UTF8String, err ? err.localizedDescription.UTF8String : "unknown");
					[fm removeItemAtPath:containerDir error:nil];
					failed++;
					continue;
				}
				NSString *dst = [containerDir stringByAppendingPathComponent:name];
				if (![fm copyItemAtPath:src toPath:dst error:&err]) {
					fprintf(stderr, "stage_sysapps: copy %s failed: %s\n",
					    name.UTF8String, err ? err.localizedDescription.UTF8String : "unknown");
					[fm removeItemAtPath:containerDir error:nil];
					failed++;
					continue;
				}
				chmod(containerDir.fileSystemRepresentation, 0755);
				chown(containerDir.fileSystemRepresentation, 33, 33);
				chown(metaPath.fileSystemRepresentation, 33, 33);
				[existing addObject:bundleID];
				staged++;
				printf("stage_sysapps: %s (%s) -> %s\n", name.UTF8String, bundleID.UTF8String, uuid.UTF8String);
			}
			printf("stage_sysapps: done (staged=%d skipped=%d failed=%d)\n", staged, skipped, failed);
			fflush(stdout);
			if (failed != 0) {
				return 1;
			}
			NSString *sentinelDir = [kSentinelPath stringByDeletingLastPathComponent];
			[fm createDirectoryAtPath:sentinelDir withIntermediateDirectories:YES attributes:nil error:nil];
			[@"" writeToFile:kSentinelPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
		}

		/* Step B (once): clear stale LaunchServices caches so lsd rebuilds with real /Applications + Containers. */
		clearStaleLaunchServicesCaches(fm);
		return 0;
	}
}
