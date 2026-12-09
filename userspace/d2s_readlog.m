#import <Foundation/Foundation.h>
#import <OSLog/OSLog.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv)
{
	@autoreleasepool {
		int argi = 1;
		OSLogEnumeratorOptions opts = 0;
		int maxBoots = 0;
		while (argi < argc && argv[argi][0] == '-') {
			if (strcmp(argv[argi], "-r") == 0) {
				opts = OSLogEnumeratorReverse;
				argi++;
			} else if (strcmp(argv[argi], "-b") == 0 && argi + 1 < argc) {
				maxBoots = atoi(argv[argi + 1]);
				argi += 2;
			} else {
				break;
			}
		}
		if (argi >= argc) {
			fprintf(stderr, "usage: d2s-readlog [-r] [-b boots] <logarchive> [WORD...]\n");
			return 2;
		}
		NSString *arc = @(argv[argi++]);
		NSMutableArray<NSString *> *words = [NSMutableArray array];
		for (; argi < argc; argi++)
			[words addObject:[@(argv[argi]) lowercaseString]];

		NSError *err = nil;
		OSLogStore *store = [OSLogStore storeWithURL:[NSURL fileURLWithPath:arc] error:&err];
		if (!store) {
			fprintf(stderr, "d2s-readlog: storeWithURL failed: %s\n", err.description.UTF8String);
			return 1;
		}
		OSLogPosition *pos = (opts & OSLogEnumeratorReverse)
		    ? [store positionWithTimeIntervalSinceEnd:0]
		    : nil;
		OSLogEnumerator *en = [store entriesEnumeratorWithOptions:opts position:pos predicate:nil error:&err];
		if (!en) {
			fprintf(stderr, "d2s-readlog: enumerator failed: %s\n", err.description.UTF8String);
			return 1;
		}
		NSDateFormatter *fmt = [NSDateFormatter new];
		fmt.dateFormat = @"yyyy-MM-dd HH:mm:ss.SSS";
		int bootsSeen = 0;
		for (OSLogEntry *e in en) {
			NSString *proc = @"", *sub = @"", *cat = @"";
			int pid = 0;
			if ([e isKindOfClass:[OSLogEntryLog class]]) {
				OSLogEntryLog *l = (OSLogEntryLog *)e;
				proc = l.process ?: @"";
				pid = l.processIdentifier;
				sub = l.subsystem ?: @"";
				cat = l.category ?: @"";
			} else if ([e isKindOfClass:[OSLogEntryActivity class]]) {
				proc = ((OSLogEntryActivity *)e).process ?: @"";
				pid = ((OSLogEntryActivity *)e).processIdentifier;
			}
			NSString *msg = e.composedMessage ?: @"";
			if (maxBoots > 0 && [msg containsString:@"=== system boot:"]) {
				printf("--- BOOT #%d (%s) %s ---\n", bootsSeen + 1,
				       [fmt stringFromDate:e.date].UTF8String, msg.UTF8String);
				fflush(stdout);
				bootsSeen++;
				if (bootsSeen >= maxBoots)
					break;
			}
			if (words.count) {
				NSString *hay = [[NSString stringWithFormat:@"%@ %@ %@ %@", proc, sub, cat, msg] lowercaseString];
				BOOL hit = NO;
				for (NSString *w in words)
					if ([hay containsString:w]) { hit = YES; break; }
				if (!hit)
					continue;
			}
			printf("%s %s[%d] %s/%s: %s\n", [fmt stringFromDate:e.date].UTF8String, proc.UTF8String, pid,
			       sub.UTF8String, cat.UTF8String, msg.UTF8String);
		}
	}
	return 0;
}
