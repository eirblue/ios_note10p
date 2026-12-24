// v668 (GPU design 25.2 / 25.7, step U1): the skeleton Metal driver bundle. It only reports a name and keeps a connection to the
// accelerator service. Built without ARC; _MTLDevice is in Metal.framework and has no public header.
#import <Foundation/Foundation.h>
#include <mach/mach.h>

extern kern_return_t IOServiceOpen(mach_port_t service, task_port_t task, uint32_t type, mach_port_t *connect);
extern kern_return_t IOServiceClose(mach_port_t connect);

@interface _MTLDevice : NSObject
- (instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

@interface N10MTLDevice : _MTLDevice {
	mach_port_t _n10conn;
}
@end

@implementation N10MTLDevice
- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
	self = [super initWithAcceleratorPort:port];
	if (self != nil && IOServiceOpen(port, mach_task_self(), 0, &_n10conn) != 0) {
		_n10conn = 0;
	}
	return self;
}

- (NSString *)name
{
	return @"N10 Mali-G76";
}

- (void)dealloc
{
	if (_n10conn != 0) {
		(void)IOServiceClose(_n10conn);
	}
	[super dealloc];
}
@end
