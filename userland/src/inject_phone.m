/*
 * libhakios.phone.dylib: inside MobilePhone, route the keypad's call button to the kernel's
 * VoLTE call (kern.hakios.cp.ims.call) and present the in-call page (gl955: custom drawn
 * function bar and summoned DTMF keypad; mute and DTMF reach voicd through sysctl).
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface NSObject (HKPhoneDynamic)
- (id)dialerView;
- (id)callButton;
- (id)lcdView;
- (NSString *)text;
@end

static const char key_digits[] = "123456789*0#";

static void
phone_diag(NSString *message)
{
	char line[600];
	int n, fd;

	n = snprintf(line, sizeof(line), "[gl955-diag] phone: %s\n", message.UTF8String);
	fd = open("/dev/console", O_WRONLY);
	if (fd >= 0) {
		if (n > 0) {
			(void)write(fd, line, (size_t)n);
		}
		close(fd);
	}
}

static NSString *
call_status_line(void)
{
	char buf[1024];
	size_t len = sizeof(buf);

	if (sysctlbyname("kern.hakios.cp.ims.call", buf, &len, NULL, 0) != 0 || len == 0) {
		return nil;
	}
	buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = 0;
	return [NSString stringWithUTF8String:buf];
}

static int
call_command(NSString *cmd)
{
	if (sysctlbyname("kern.hakios.cp.ims.call", NULL, NULL, (void *)cmd.UTF8String, cmd.length) != 0) {
		return errno;
	}
	return 0;
}

static BOOL
ims_ready(void)
{
	char buf[512];
	size_t len = sizeof(buf);

	if (sysctlbyname("kern.hakios.cp.ims.status", buf, &len, NULL, 0) != 0 || len == 0) {
		return NO;
	}
	buf[len < sizeof(buf) ? len : sizeof(buf) - 1] = 0;
	return strstr(buf, "ready=1") != NULL;
}

static NSString *
field_of(NSString *line, NSString *key)
{
	NSString *prefix = [key stringByAppendingString:@"="];

	for (NSString *part in [line componentsSeparatedByString:@" "]) {
		if ([part hasPrefix:prefix]) {
			return [part substringFromIndex:prefix.length];
		}
	}
	return @"";
}

static NSString *
dialable_number(NSString *text)
{
	if (![text isKindOfClass:NSString.class]) {
		return nil;
	}
	NSCharacterSet *formatting = [NSCharacterSet characterSetWithCharactersInString:
	    @" ()\u00a0\u2007\u202f\u200e\u200f\u202a\u202b\u202c\u202d\u202e\u2066\u2067\u2068\u2069"];
	NSString *number = [[text componentsSeparatedByCharactersInSet:formatting] componentsJoinedByString:@""];

	if (number.length == 0 || number.length > 32) {
		return nil;
	}
	for (NSUInteger i = 0; i < number.length; i++) {
		unichar c = [number characterAtIndex:i];

		if (!((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#')) {
			return nil;
		}
	}
	return number;
}

/* One view draws the whole 3x4 DTMF keypad and picks the key from the touch point. */
@interface HKKeypadView : UIView
@property(nonatomic, copy) void (^onDigit)(NSInteger index);
@property(nonatomic, getter=isEnabled) BOOL enabled;
@end

@implementation HKKeypadView

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		self.backgroundColor = [UIColor clearColor];
		self.opaque = NO;
		self.contentMode = UIViewContentModeRedraw;
		_enabled = NO;
		self.userInteractionEnabled = NO;
	}
	return self;
}

- (void)setEnabled:(BOOL)enabled
{
	_enabled = enabled;
	self.userInteractionEnabled = enabled;
	self.alpha = enabled ? 1.0 : 0.4;
	[self setNeedsDisplay];
}

- (CGRect)rectForIndex:(NSInteger)idx
{
	const CGFloat gap = 12.0, rowGap = 10.0;
	CGFloat w = (self.bounds.size.width - 2 * gap) / 3.0;
	CGFloat h = (self.bounds.size.height - 3 * rowGap) / 4.0;
	NSInteger row = idx / 3, col = idx % 3;

	return CGRectMake(col * (w + gap), row * (h + rowGap), w, h);
}

- (void)drawRect:(CGRect)rect
{
	NSMutableDictionary *attrs = [NSMutableDictionary dictionary];
	NSMutableParagraphStyle *para = [[NSMutableParagraphStyle alloc] init];

	para.alignment = NSTextAlignmentCenter;
	[attrs setObject:[UIFont systemFontOfSize:28 weight:UIFontWeightRegular] forKey:NSFontAttributeName];
	[attrs setObject:UIColor.systemBlueColor forKey:NSForegroundColorAttributeName];
	[attrs setObject:para forKey:NSParagraphStyleAttributeName];
	for (NSInteger idx = 0; idx < 12; idx++) {
		CGRect r = [self rectForIndex:idx];
		UIBezierPath *path = [UIBezierPath bezierPathWithRoundedRect:r cornerRadius:r.size.height / 2.0];
		NSString *digit = [NSString stringWithFormat:@"%c", key_digits[idx]];
		CGSize size = [digit sizeWithAttributes:attrs];

		[UIColor.secondarySystemBackgroundColor setFill];
		[path fill];
		[digit drawInRect:CGRectMake(CGRectGetMidX(r) - size.width / 2.0, CGRectGetMidY(r) - size.height / 2.0,
		    size.width, size.height) withAttributes:attrs];
	}
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	UITouch *touch = [touches anyObject];

	if (!self.enabled || touch == nil) {
		[super touchesEnded:touches withEvent:event];
		return;
	}
	CGPoint p = [touch locationInView:self];
	for (NSInteger idx = 0; idx < 12; idx++) {
		if (CGRectContainsPoint([self rectForIndex:idx], p)) {
			if (self.onDigit != nil) {
				self.onDigit(idx);
			}
			return;
		}
	}
}

@end

/* One view draws the three circular function keys (mute, keypad, speaker). */
@interface HKFunctionBar : UIView
@property(nonatomic, copy) void (^onTap)(NSInteger index);
@property(nonatomic) BOOL muted;
@property(nonatomic) BOOL keypadShown;
@property(nonatomic) BOOL speakerOn;
@end

@implementation HKFunctionBar

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		self.backgroundColor = [UIColor clearColor];
		self.opaque = NO;
		self.contentMode = UIViewContentModeRedraw;
	}
	return self;
}

- (void)setMuted:(BOOL)muted
{
	_muted = muted;
	[self setNeedsDisplay];
}

- (void)setKeypadShown:(BOOL)keypadShown
{
	_keypadShown = keypadShown;
	[self setNeedsDisplay];
}

- (void)setSpeakerOn:(BOOL)speakerOn
{
	_speakerOn = speakerOn;
	[self setNeedsDisplay];
}

- (CGRect)rectForIndex:(NSInteger)idx
{
	CGFloat diameter = MIN(66.0, self.bounds.size.height - 8.0);
	CGFloat cell = self.bounds.size.width / 3.0;
	CGFloat cx = cell * (idx + 0.5);

	return CGRectMake(cx - diameter / 2.0, (self.bounds.size.height - diameter) / 2.0, diameter, diameter);
}

- (void)drawRect:(CGRect)rect
{
	for (NSInteger idx = 0; idx < 3; idx++) {
		CGRect r = [self rectForIndex:idx];
		BOOL selected = idx == 0 ? self.muted : idx == 1 ? self.keypadShown : self.speakerOn;
		NSString *title = idx == 0 ? @"静音" : idx == 1 ? @"键盘" : @"免提";
		NSMutableDictionary *attrs = [NSMutableDictionary dictionary];
		NSMutableParagraphStyle *para = [[NSMutableParagraphStyle alloc] init];
		UIBezierPath *path = [UIBezierPath bezierPathWithOvalInRect:r];
		CGSize size;

		para.alignment = NSTextAlignmentCenter;
		[attrs setObject:[UIFont systemFontOfSize:17 weight:UIFontWeightMedium] forKey:NSFontAttributeName];
		[attrs setObject:(selected ? UIColor.whiteColor : UIColor.systemBlueColor) forKey:NSForegroundColorAttributeName];
		[attrs setObject:para forKey:NSParagraphStyleAttributeName];
		[(selected ? UIColor.systemBlueColor : UIColor.secondarySystemBackgroundColor) setFill];
		[path fill];
		size = [title sizeWithAttributes:attrs];
		[title drawInRect:CGRectMake(CGRectGetMidX(r) - size.width / 2.0, CGRectGetMidY(r) - size.height / 2.0,
		    size.width, size.height) withAttributes:attrs];
	}
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event
{
	UITouch *touch = [touches anyObject];
	CGPoint p;
	NSInteger idx;

	if (touch == nil) {
		[super touchesEnded:touches withEvent:event];
		return;
	}
	p = [touch locationInView:self];
	idx = (NSInteger)(p.x / (self.bounds.size.width / 3.0));
	if (idx < 0 || idx > 2) {
		[super touchesEnded:touches withEvent:event];
		return;
	}
	if (self.onTap != nil) {
		self.onTap(idx);
	}
}

@end

@interface HKCallViewController : UIViewController
@property(nonatomic, copy) NSString *number;
@end

@implementation HKCallViewController {
	UILabel *_numberLabel, *_stateLabel;
	HKKeypadView *_keypad;
	HKFunctionBar *_functionBar;
	UIButton *_actionButton;
	NSTimer *_timer;
	NSString *_state;
	BOOL _submitted;
	BOOL _ended;
	BOOL _muted;
	BOOL _keypadShown;
	BOOL _speakerOn;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = UIColor.systemBackgroundColor;

	_numberLabel = [[UILabel alloc] init];
	_numberLabel.text = self.number;
	_numberLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleLargeTitle];
	_numberLabel.textAlignment = NSTextAlignmentCenter;

	_stateLabel = [[UILabel alloc] init];
	_stateLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleTitle2];
	_stateLabel.textColor = UIColor.secondaryLabelColor;
	_stateLabel.textAlignment = NSTextAlignmentCenter;
	_stateLabel.numberOfLines = 2;
	_stateLabel.text = @"正在等待网络就绪…";

	__weak HKCallViewController *weakSelf = self;

	_keypad = [[HKKeypadView alloc] init];
	_keypad.translatesAutoresizingMaskIntoConstraints = NO;
	_keypad.hidden = YES;
	_keypad.onDigit = ^(NSInteger index) {
		[weakSelf digitSelected:index];
	};
	[[_keypad.heightAnchor constraintEqualToConstant:254] setActive:YES];

	_functionBar = [[HKFunctionBar alloc] init];
	_functionBar.translatesAutoresizingMaskIntoConstraints = NO;
	_functionBar.hidden = YES;
	_functionBar.onTap = ^(NSInteger index) {
		[weakSelf functionTapped:index];
	};
	[[_functionBar.heightAnchor constraintEqualToConstant:82] setActive:YES];

	_actionButton = [UIButton buttonWithType:UIButtonTypeSystem];
	_actionButton.backgroundColor = UIColor.systemRedColor;
	_actionButton.layer.cornerRadius = 12;
	[_actionButton setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
	[_actionButton setTitle:@"挂断" forState:UIControlStateNormal];
	[_actionButton addTarget:self action:@selector(actionTapped) forControlEvents:UIControlEventTouchUpInside];

	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[_numberLabel, _stateLabel, _keypad, _functionBar, _actionButton]];
	stack.axis = UILayoutConstraintAxisVertical;
	stack.spacing = 16;
	stack.alignment = UIStackViewAlignmentFill;
	stack.translatesAutoresizingMaskIntoConstraints = NO;
	[self.view addSubview:stack];
	UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
	[NSLayoutConstraint activateConstraints:@[
		[stack.centerYAnchor constraintEqualToAnchor:safe.centerYAnchor],
		[stack.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor constant:28],
		[stack.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor constant:-28],
		[_actionButton.heightAnchor constraintEqualToConstant:54],
	]];
}

- (void)viewDidAppear:(BOOL)animated
{
	[super viewDidAppear:animated];
	phone_diag(@"call page appeared");
	[self refreshCall];
	_timer = [NSTimer scheduledTimerWithTimeInterval:0.3 repeats:YES block:^(NSTimer *t) {
		[self refreshCall];
	}];
}

- (void)viewWillDisappear:(BOOL)animated
{
	[super viewWillDisappear:animated];
	[_timer invalidate];
	_timer = nil;
}

- (void)markEndedWithText:(NSString *)text
{
	_stateLabel.text = text;
	_ended = YES;
	_keypad.hidden = YES;
	_functionBar.hidden = YES;
	_actionButton.backgroundColor = UIColor.systemGrayColor;
	[_actionButton setTitle:@"完成" forState:UIControlStateNormal];
}

- (void)refreshCall
{
	if (_ended) {
		return;
	}
	if (!_submitted) {
		if (!ims_ready()) {
			_stateLabel.text = @"正在等待网络就绪…";
			return;
		}
		int error = call_command([@"dial " stringByAppendingString:self.number]);
		char msg[64];

		snprintf(msg, sizeof(msg), "dial errno=%d", error);
		phone_diag([NSString stringWithUTF8String:msg]);
		if (error == 0) {
			_submitted = YES;
			_stateLabel.text = @"正在拨号…";
			return;
		}
		if (error == ENETDOWN || error == EAGAIN) {
			_stateLabel.text = @"正在等待网络就绪…";
			return;
		}
		[self markEndedWithText:[NSString stringWithFormat:@"拨号请求失败（%d）", error]];
		return;
	}

	NSString *line = call_status_line();
	NSString *state = line != nil ? field_of(line, @"state") : @"";
	NSString *last = line != nil ? field_of(line, @"last") : @"";
	BOOL active = [state isEqualToString:@"active"];

	_functionBar.hidden = !active;
	_keypad.hidden = !(active && _keypadShown);
	_keypad.enabled = active && _keypadShown;
	_functionBar.muted = _muted;
	_functionBar.keypadShown = _keypadShown;
	_functionBar.speakerOn = _speakerOn;
	if (![state isEqualToString:_state]) {
		phone_diag([NSString stringWithFormat:@"call state %@ -> %@ last=%@", _state ?: @"", state, last]);
		_state = [state copy];
	}
	if ([state isEqualToString:@"dialing"]) {
		_stateLabel.text = @"正在拨号…";
	} else if ([state isEqualToString:@"early"]) {
		_stateLabel.text = [last isEqualToString:@"180"] ? @"对方振铃中…" : @"正在接通…";
	} else if (active) {
		_stateLabel.text = @"已接通";
	} else if ([state isEqualToString:@"ending"]) {
		_stateLabel.text = @"正在挂断…";
	} else if ([state isEqualToString:@"ended"] || [state isEqualToString:@"idle"]) {
		[self markEndedWithText:@"通话结束"];
	} else if ([state isEqualToString:@"failed"]) {
		[self markEndedWithText:[NSString stringWithFormat:@"呼叫失败（%@）", last]];
	}
}

- (void)functionTapped:(NSInteger)index
{
	if (_ended || !_submitted) {
		return;
	}
	if (index == 0) {
		_muted = !_muted;
		(void)call_command(_muted ? @"mute 1" : @"mute 0");
		_functionBar.muted = _muted;
		phone_diag(_muted ? @"mute on" : @"mute off");
	} else if (index == 1) {
		_keypadShown = !_keypadShown;
		_functionBar.keypadShown = _keypadShown;
		[UIView animateWithDuration:0.2 animations:^{
			self->_keypad.hidden = !(self->_keypadShown && !self->_ended);
		}];
		_keypad.enabled = _keypadShown;
		phone_diag(_keypadShown ? @"keypad shown" : @"keypad hidden");
	} else if (index == 2) {
		_speakerOn = !_speakerOn;
		_functionBar.speakerOn = _speakerOn;
		phone_diag(_speakerOn ? @"speaker on" : @"speaker off");
	}
}

- (void)digitSelected:(NSInteger)index
{
	char cmd[16];

	if (_ended || !_submitted || index < 0 || index >= 12) {
		return;
	}
	snprintf(cmd, sizeof(cmd), "dtmf %c", key_digits[index]);
	int error = call_command([NSString stringWithUTF8String:cmd]);

	if (error == 0) {
		phone_diag(@"dtmf queued");
	} else {
		char msg[64];

		snprintf(msg, sizeof(msg), "dtmf errno=%d", error);
		phone_diag([NSString stringWithUTF8String:msg]);
	}
}

- (void)actionTapped
{
	if (_ended) {
		[self dismissViewControllerAnimated:YES completion:nil];
		return;
	}
	if (!_submitted) {
		[self dismissViewControllerAnimated:YES completion:nil];
		return;
	}
	(void)call_command(@"hangup");
	_actionButton.enabled = NO;
	[_actionButton setTitle:@"正在挂断…" forState:UIControlStateNormal];
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		_actionButton.enabled = YES;
	});
}

@end

static void (*original_dial)(UIViewController *, SEL, UIControl *);
static void (*original_update)(UIViewController *, SEL, id);

static void
start_phone_call(UIViewController *controller, NSString *number)
{
	if (controller.presentedViewController) {
		phone_diag(@"present skipped: already presenting");
		return;
	}
	HKCallViewController *page = [[HKCallViewController alloc] init];

	page.number = number;
	page.modalPresentationStyle = UIModalPresentationFullScreen;
	[controller presentViewController:page animated:YES completion:nil];
}

static void
keypad_dial(UIViewController *controller, SEL cmd, UIControl *sender)
{
	id dialer = [controller dialerView];
	id callButton = [dialer callButton];

	if (!sender || sender != callButton) {
		phone_diag(@"dial bypass: sender");
		original_dial(controller, cmd, sender);
		return;
	}
	if (!controller.viewIfLoaded.window) {
		phone_diag(@"dial bypass: no window");
		original_dial(controller, cmd, sender);
		return;
	}
	id lcd = [dialer lcdView];
	NSString *number = [lcd respondsToSelector:@selector(text)] ? dialable_number([lcd text]) : nil;

	if (number == nil) {
		phone_diag(@"dial bypass: no number");
		original_dial(controller, cmd, sender);
		return;
	}
	phone_diag(@"native call button tapped");
	start_phone_call(controller, number);
}

static void
keypad_update(UIViewController *controller, SEL cmd, id event)
{
	original_update(controller, cmd, event);
	id dialer = [controller dialerView];
	id lcd = [dialer lcdView];

	if ([lcd respondsToSelector:@selector(text)] && dialable_number([lcd text]) != nil) {
		UIControl *button = [dialer callButton];

		button.enabled = YES;
	}
}

__attribute__((constructor)) static void
install_phone_keypad(void)
{
	if (strcmp(getprogname(), "MobilePhone") != 0) {
		return;
	}
	dispatch_async(dispatch_get_main_queue(), ^{
		Class dialer = NSClassFromString(@"DialerController");
		SEL call = sel_registerName("_callButtonPressed:");
		SEL update = sel_registerName("_updateCallButtonEnabledState:");
		Method callMethod = dialer ? class_getInstanceMethod(dialer, call) : NULL;
		Method updateMethod = dialer ? class_getInstanceMethod(dialer, update) : NULL;

		if (!callMethod || !updateMethod || method_getNumberOfArguments(callMethod) != 3 ||
		    method_getNumberOfArguments(updateMethod) != 3) {
			phone_diag(@"native call button selectors unavailable");
			return;
		}
		original_dial = (void *)method_getImplementation(callMethod);
		original_update = (void *)method_getImplementation(updateMethod);
		class_replaceMethod(dialer, call, (IMP)keypad_dial, method_getTypeEncoding(callMethod));
		class_replaceMethod(dialer, update, (IMP)keypad_update, method_getTypeEncoding(updateMethod));
		phone_diag(@"native call button installed");
	});
}
