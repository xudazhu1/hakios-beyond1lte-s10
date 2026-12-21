/*
 * libhakios.phone.dylib: inside MobilePhone, route the keypad's call button to the kernel's
 * VoLTE call (kern.hakios.cp.ims.call) and present the in-call page with a DTMF dialpad
 * (gl953: AudioQueue + RFC 4733 DTMF through voicd).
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

static NSArray<NSString *> *
keypad_keys(void)
{
	return @[@"1", @"2", @"3", @"4", @"5", @"6", @"7", @"8", @"9", @"*", @"0", @"#"];
}

static void
phone_diag(NSString *message)
{
	char line[400];
	int n, fd;

	n = snprintf(line, sizeof(line), "[gl953-diag] phone: %s\n", message.UTF8String);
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
	char buf[768];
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

@interface HKCallViewController : UIViewController
@property(nonatomic, copy) NSString *number;
@end

@implementation HKCallViewController {
	UILabel *_numberLabel, *_stateLabel;
	UIStackView *_keypad;
	NSArray<UIButton *> *_digitButtons;
	UIButton *_actionButton;
	NSTimer *_timer;
	NSString *_state;
	BOOL _submitted;
	BOOL _ended;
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

	NSArray<NSString *> *keys = keypad_keys();
	NSMutableArray<UIButton *> *buttons = [NSMutableArray arrayWithCapacity:keys.count];
	UIStackView *keypadRows = [[UIStackView alloc] init];
	keypadRows.axis = UILayoutConstraintAxisVertical;
	keypadRows.spacing = 10;
	keypadRows.distribution = UIStackViewDistributionFillEqually;
	for (NSUInteger r = 0; r < 4; r++) {
		NSMutableArray<UIButton *> *rowButtons = [NSMutableArray arrayWithCapacity:3];
		for (NSUInteger c = 0; c < 3; c++) {
			NSUInteger idx = r * 3 + c;
			UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];

			[button setTitle:keys[idx] forState:UIControlStateNormal];
			button.titleLabel.font = [UIFont preferredFontForTextStyle:UIFontTextStyleTitle1];
			button.backgroundColor = UIColor.secondarySystemBackgroundColor;
			button.layer.cornerRadius = 28;
			button.tag = (NSInteger)idx;
			[button.heightAnchor constraintEqualToConstant:56].active = YES;
			[button addTarget:self action:@selector(digitTapped:) forControlEvents:UIControlEventTouchUpInside];
			button.enabled = NO;
			button.alpha = 0.4;
			[rowButtons addObject:button];
			[buttons addObject:button];
		}
		UIStackView *row = [[UIStackView alloc] initWithArrangedSubviews:rowButtons];

		row.axis = UILayoutConstraintAxisHorizontal;
		row.spacing = 12;
		row.distribution = UIStackViewDistributionFillEqually;
		[keypadRows addArrangedSubview:row];
	}
	_keypad = keypadRows;
	_digitButtons = buttons;

	_actionButton = [UIButton buttonWithType:UIButtonTypeSystem];
	_actionButton.backgroundColor = UIColor.systemRedColor;
	_actionButton.layer.cornerRadius = 12;
	[_actionButton setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];
	[_actionButton setTitle:@"挂断" forState:UIControlStateNormal];
	[_actionButton addTarget:self action:@selector(actionTapped) forControlEvents:UIControlEventTouchUpInside];

	UIStackView *stack = [[UIStackView alloc] initWithArrangedSubviews:@[_numberLabel, _stateLabel, _keypad, _actionButton]];
	stack.axis = UILayoutConstraintAxisVertical;
	stack.spacing = 18;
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

- (void)setKeypadEnabled:(BOOL)enabled
{
	_keypad.alpha = enabled ? 1.0 : 0.4;
	for (UIButton *button in _digitButtons) {
		button.enabled = enabled;
	}
}

- (void)markEndedWithText:(NSString *)text
{
	_stateLabel.text = text;
	_ended = YES;
	[self setKeypadEnabled:NO];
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

		phone_diag([NSString stringWithFormat:@"dial errno=%d", error]);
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

	[self setKeypadEnabled:active];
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

- (void)digitTapped:(UIButton *)sender
{
	NSArray<NSString *> *keys = keypad_keys();

	if (_ended || !_submitted || sender.tag < 0 || (NSUInteger)sender.tag >= keys.count) {
		return;
	}
	int error = call_command([@"dtmf " stringByAppendingString:keys[(NSUInteger)sender.tag]]);

	if (error == 0) {
		phone_diag(@"dtmf queued");
	} else {
		phone_diag([NSString stringWithFormat:@"dtmf errno=%d", error]);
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
