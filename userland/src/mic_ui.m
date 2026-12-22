/*
 * mic_ui.m: temporary gl991 microphone test page shown inside SpringBoard.
 *
 * Addressed to building and verifying the CS47L93 microphone routes without a shell:
 * four buttons select /dev/hakios-mic's MAIN, SECOND, HEADSET or DUAL source and the
 * page shows live per-channel RMS/peak from the kernel.  Meant to be removed once the
 * microphones are verified.
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "hakios.audio.h"

static UIWindow *gMicTestWindow;
static UIWindow *gMicPreviousKeyWindow;
static id gMicTestController;

void hakios_mic_test_show(void);

static uint64_t
mic_ui_now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static double
mic_ui_dbfs(double rms)
{
	return rms <= 0 ? -120.0 : 20.0 * log10(rms / 32768.0);
}

static UILabel *
mic_ui_label(UIFont *font, UIColor *color)
{
	UILabel *label = [[UILabel alloc] initWithFrame:CGRectZero];

	label.font = font;
	label.textColor = color;
	label.backgroundColor = [UIColor clearColor];
	label.textAlignment = NSTextAlignmentCenter;
	label.numberOfLines = 0;
	label.adjustsFontSizeToFitWidth = YES;
	label.minimumScaleFactor = 0.55;
	return label;
}

@interface HKMicTestController : UIViewController
@property (nonatomic, strong) UILabel *titleLabel;
@property (nonatomic, strong) UILabel *sourceLabel;
@property (nonatomic, strong) UILabel *instructionLabel;
@property (nonatomic, strong) UILabel *levelLabel;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) NSArray<UIButton *> *sourceButtons;
@property (nonatomic, strong) UIButton *closeButton;
@property (nonatomic, strong) NSTimer *timer;
@property (nonatomic, assign) int micFd;
@property (nonatomic, assign) uint32_t source;
@property (nonatomic, assign) uint64_t startedMs;
@property (nonatomic, assign) uint64_t frames;
@property (nonatomic, assign) uint64_t sqL;
@property (nonatomic, assign) uint64_t sqR;
@property (nonatomic, assign) uint64_t diffSq;
@property (nonatomic, assign) uint32_t peakL;
@property (nonatomic, assign) uint32_t peakR;
@property (nonatomic, assign) uint32_t zeroL;
@property (nonatomic, assign) uint32_t zeroR;
@property (nonatomic, assign) uint32_t countL;
@property (nonatomic, assign) uint32_t countR;
@end

@implementation HKMicTestController

- (instancetype)init
{
	self = [super init];
	if (self != nil) {
		_micFd = -1;
		_source = HAKIOS_MIC_MAIN;
	}
	return self;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor colorWithRed:0.07 green:0.08 blue:0.10 alpha:1.0];

	_titleLabel = mic_ui_label([UIFont boldSystemFontOfSize:26], [UIColor whiteColor]);
	_titleLabel.text = @"麦克风测试 (gl991)";
	_sourceLabel = mic_ui_label([UIFont boldSystemFontOfSize:22], [UIColor colorWithRed:0.35 green:0.85 blue:1.0 alpha:1.0]);
	_instructionLabel = mic_ui_label([UIFont systemFontOfSize:16], [UIColor colorWithWhite:0.88 alpha:1.0]);
	_levelLabel = mic_ui_label([UIFont monospacedDigitSystemFontOfSize:20 weight:UIFontWeightMedium], [UIColor whiteColor]);
	_statusLabel = mic_ui_label([UIFont boldSystemFontOfSize:18], [UIColor colorWithRed:1.0 green:0.78 blue:0.25 alpha:1.0]);

	NSMutableArray<UIButton *> *buttons = [NSMutableArray arrayWithCapacity:4];
	NSArray<NSString *> *titles = @[ @"主麦\nMAIN", @"副麦\nSECOND", @"耳机麦\nHEADSET", @"双麦\nDUAL" ];
	for (NSUInteger i = 0; i < titles.count; i++) {
		UIButton *button = [UIButton buttonWithType:UIButtonTypeSystem];

		button.tag = (NSInteger)i;
		[button setTitle:titles[i] forState:UIControlStateNormal];
		[button setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
		button.titleLabel.font = [UIFont boldSystemFontOfSize:16];
		button.titleLabel.numberOfLines = 0;
		button.titleLabel.textAlignment = NSTextAlignmentCenter;
		button.backgroundColor = [UIColor colorWithRed:0.18 green:0.25 blue:0.35 alpha:1.0];
		button.layer.cornerRadius = 12;
		button.layer.masksToBounds = YES;
		[button addTarget:self action:@selector(sourceTapped:) forControlEvents:UIControlEventTouchUpInside];
		[buttons addObject:button];
		[self.view addSubview:button];
	}
	_sourceButtons = buttons;

	_closeButton = [UIButton buttonWithType:UIButtonTypeSystem];
	[_closeButton setTitle:@"关闭测试页" forState:UIControlStateNormal];
	[_closeButton setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	_closeButton.titleLabel.font = [UIFont boldSystemFontOfSize:18];
	_closeButton.backgroundColor = [UIColor colorWithRed:0.55 green:0.16 blue:0.16 alpha:1.0];
	_closeButton.layer.cornerRadius = 12;
	_closeButton.layer.masksToBounds = YES;
	[_closeButton addTarget:self action:@selector(closeTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.view addSubview:_closeButton];

	for (UILabel *label in @[ _titleLabel, _sourceLabel, _instructionLabel, _levelLabel, _statusLabel ]) {
		[self.view addSubview:label];
	}
	[self updateSourceChrome];
}

- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	CGRect bounds = self.view.bounds;
	CGFloat width = bounds.size.width;
	CGFloat height = bounds.size.height;
	CGFloat margin = 16;
	CGFloat top = self.view.safeAreaInsets.top + 8;
	CGFloat bottom = height - self.view.safeAreaInsets.bottom - 14;
	CGFloat rowsY, rowHeight = 60, gap = 10, closeHeight = 50;

	if (width <= 0 || height <= 0) {
		return;
	}
	_titleLabel.frame = CGRectMake(margin, top, width - 2 * margin, 34);
	_sourceLabel.frame = CGRectMake(margin, top + 40, width - 2 * margin, 40);
	_instructionLabel.frame = CGRectMake(margin, top + 86, width - 2 * margin, 76);
	_levelLabel.frame = CGRectMake(margin, top + 168, width - 2 * margin, 188);
	_statusLabel.frame = CGRectMake(margin, top + 362, width - 2 * margin, 34);
	_closeButton.frame = CGRectMake(margin, bottom - closeHeight, width - 2 * margin, closeHeight);

	rowsY = bottom - closeHeight - gap - rowHeight - gap - rowHeight;
	if (rowsY < top + 402) {
		rowsY = top + 402;
	}
	CGFloat buttonWidth = (width - 2 * margin - gap) / 2;
	for (NSUInteger i = 0; i < _sourceButtons.count; i++) {
		CGFloat x = margin + (i % 2) * (buttonWidth + gap);
		CGFloat y = rowsY + (i / 2) * (rowHeight + gap);

		_sourceButtons[i].frame = CGRectMake(x, y, buttonWidth, rowHeight);
	}
}

- (void)updateSourceChrome
{
	static const char *instructions[] = {
		"对着底部主麦说话或轻敲\n（主麦 IN3L / DMIC1）",
		"对着第二颗内部麦克风说话或轻敲\n（副麦 IN4L / DMIC2）",
		"请插上带麦克风的耳机\n对着耳机麦克风说话或轻敲（IN1L）",
		"同时采集左右声道：左=主麦，右=副麦\n分别对两颗麦克风发声，左右数值应不同",
	};
	uint32_t source = _source > HAKIOS_MIC_DUAL ? HAKIOS_MIC_MAIN : _source;

	if (source == HAKIOS_MIC_MAIN) {
		_sourceLabel.text = @"当前：主麦 MAIN";
	} else if (source == HAKIOS_MIC_SECOND) {
		_sourceLabel.text = @"当前：副麦 SECOND";
	} else if (source == HAKIOS_MIC_HEADSET) {
		_sourceLabel.text = @"当前：耳机麦 HEADSET";
	} else {
		_sourceLabel.text = @"当前：双麦 DUAL（左主麦 / 右副麦）";
	}
	_instructionLabel.text = [NSString stringWithUTF8String:instructions[source]];
	_levelLabel.text = @"等待音频…";
	for (NSUInteger i = 0; i < _sourceButtons.count; i++) {
		_sourceButtons[i].backgroundColor = (i == source) ?
		    [UIColor colorWithRed:0.12 green:0.52 blue:0.42 alpha:1.0] :
		    [UIColor colorWithRed:0.18 green:0.25 blue:0.35 alpha:1.0];
	}
}

- (void)stopTimer
{
	[_timer invalidate];
	_timer = nil;
}

- (void)stopCapture
{
	[self stopTimer];
	if (_micFd >= 0) {
		close(_micFd);
		_micFd = -1;
	}
}

- (void)selectSource:(uint32_t)source
{
	struct hakios_mic_source config;

	[self stopCapture];
	_source = source;
	_frames = 0;
	_sqL = _sqR = _diffSq = 0;
	_peakL = _peakR = 0;
	_zeroL = _zeroR = 0;
	_countL = _countR = 0;
	_startedMs = mic_ui_now_ms();
	[self updateSourceChrome];

	_micFd = open(HAKIOS_MIC_DEVICE, O_RDONLY | O_NONBLOCK);
	if (_micFd < 0) {
		_levelLabel.text = [NSString stringWithFormat:@"打开 %s 失败\n%s", HAKIOS_MIC_DEVICE, strerror(errno)];
		_statusLabel.text = @"打不开麦克风设备";
		return;
	}
	config.source = source;
	config.channels = 0;
	if (ioctl(_micFd, HAKIOS_MIC_SET_SOURCE, &config) < 0) {
		int error = errno;

		close(_micFd);
		_micFd = -1;
		_levelLabel.text = [NSString stringWithFormat:@"切换麦克风源失败\n%s", strerror(error)];
		_statusLabel.text = @"内核拒绝了麦克风源";
		return;
	}
	_statusLabel.text = @"等待声音… 请说话或轻敲麦克风";
	self.timer = [NSTimer timerWithTimeInterval:0.08 target:self selector:@selector(tick) userInfo:nil repeats:YES];
	[[NSRunLoop mainRunLoop] addTimer:_timer forMode:NSRunLoopCommonModes];
}

- (void)sourceTapped:(UIButton *)sender
{
	uint32_t source = (uint32_t)sender.tag;

	if (source > HAKIOS_MIC_DUAL) {
		source = HAKIOS_MIC_MAIN;
	}
	[self selectSource:source];
}

- (void)tick
{
	uint8_t buffer[8192];
	uint32_t channels = (_source == HAKIOS_MIC_DUAL) ? 2 : 1;
	int reads;

	if (_micFd < 0) {
		return;
	}
	for (reads = 0; reads < 4; reads++) {
		ssize_t got = read(_micFd, buffer, sizeof(buffer));
		uint32_t samples, i;

		if (got <= 0) {
			break;
		}
		samples = (uint32_t)got / 2;
		if (channels == 2) {
			for (i = 0; i + 1 < samples; i += 2) {
				int32_t l = ((const int16_t *)buffer)[i];
				int32_t r = ((const int16_t *)buffer)[i + 1];
				uint32_t al = (uint32_t)(l < 0 ? -l : l);
				uint32_t ar = (uint32_t)(r < 0 ? -r : r);
				int64_t d = (int64_t)l - r;

				_sqL += (uint64_t)((int64_t)l * l);
				_sqR += (uint64_t)((int64_t)r * r);
				_diffSq += (uint64_t)(d < 0 ? -d * d : d * d);
				if (al > _peakL) _peakL = al;
				if (ar > _peakR) _peakR = ar;
				_zeroL += (l == 0);
				_zeroR += (r == 0);
				_countL++;
				_countR++;
				_frames++;
			}
		} else {
			for (i = 0; i < samples; i++) {
				int32_t s = ((const int16_t *)buffer)[i];
				uint32_t a = (uint32_t)(s < 0 ? -s : s);

				_sqL += (uint64_t)((int64_t)s * s);
				if (a > _peakL) _peakL = a;
				_zeroL += (s == 0);
				_countL++;
				_frames++;
			}
		}
	}
	if (_frames == 0) {
		_levelLabel.text = @"尚未收到音频帧\n等待采集启动…";
		return;
	}
	double elapsed = (double)(mic_ui_now_ms() - _startedMs) / 1000.0;
	if (channels == 2) {
		double lrms = sqrt((double)_sqL / (double)_frames);
		double rrms = sqrt((double)_sqR / (double)_frames);
		double drms = sqrt((double)_diffSq / (double)_frames);

		_levelLabel.text = [NSString stringWithFormat:
		    @"左 L  RMS %.1f dBFS  峰值 %u\n右 R  RMS %.1f dBFS  峰值 %u\nL-R 差值 %.1f dBFS\n已采集 %.1f 秒",
		    mic_ui_dbfs(lrms), _peakL, mic_ui_dbfs(rrms), _peakR, mic_ui_dbfs(drms), elapsed];
		if (_peakL > 80 || _peakR > 80) {
			_statusLabel.textColor = [UIColor colorWithRed:0.35 green:0.9 blue:0.45 alpha:1.0];
			_statusLabel.text = @"检测到声音";
		} else {
			_statusLabel.textColor = [UIColor colorWithRed:1.0 green:0.78 blue:0.25 alpha:1.0];
			_statusLabel.text = @"等待声音… 请说话或轻敲麦克风";
		}
	} else {
		double rms = sqrt((double)_sqL / (double)_frames);
		double zeroPercent = _countL ? 100.0 * (double)_zeroL / (double)_countL : 0.0;

		_levelLabel.text = [NSString stringWithFormat:
		    @"单声道 RMS %.1f dBFS\n峰值 %u / 32768\n零样本 %.0f%%\n已采集 %.1f 秒",
		    mic_ui_dbfs(rms), _peakL, zeroPercent, elapsed];
		if (_peakL > 80) {
			_statusLabel.textColor = [UIColor colorWithRed:0.35 green:0.9 blue:0.45 alpha:1.0];
			_statusLabel.text = @"检测到声音";
		} else {
			_statusLabel.textColor = [UIColor colorWithRed:1.0 green:0.78 blue:0.25 alpha:1.0];
			_statusLabel.text = @"等待声音… 请说话或轻敲麦克风";
		}
	}
}

- (void)closeTapped
{
	UIWindow *window = gMicTestWindow;
	UIWindow *previous = gMicPreviousKeyWindow;

	[self stopCapture];
	gMicTestWindow = nil;
	gMicPreviousKeyWindow = nil;
	gMicTestController = nil;
	window.hidden = YES;
	window.rootViewController = nil;
	if (previous != nil) {
		[previous makeKeyAndVisible];
	}
}

- (void)viewDidDisappear:(BOOL)animated
{
	[super viewDidDisappear:animated];
	[self stopCapture];
}

@end

static int gMicTestAttempts;

static void
mic_ui_retry_show(void)
{
	if (gMicTestWindow != nil) {
		return;
	}
	if (gMicTestAttempts++ >= 20) {
		return;
	}
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
		hakios_mic_test_show();
	});
}

void
hakios_mic_test_show(void)
{
	UIApplication *application;
	UIWindow *base = nil;
	UIWindow *window;
	UIWindowScene *scene = nil;
	HKMicTestController *controller;

	if (gMicTestWindow != nil) {
		[gMicTestWindow makeKeyAndVisible];
		return;
	}
	application = [UIApplication sharedApplication];
	if (application == nil) {
		return;
	}
	for (UIWindow *candidate in application.windows) {
		if (candidate.bounds.size.width > 0 && candidate.windowScene != nil) {
			base = candidate;
			break;
		}
	}
	if (base == nil) {
		for (UIWindow *candidate in application.windows) {
			if (candidate.bounds.size.width > 0) {
				base = candidate;
				break;
			}
		}
	}
	if (base != nil) {
		scene = base.windowScene;
	}
	if (scene == nil) {
		for (UIScene *candidate in application.connectedScenes) {
			if ([candidate isKindOfClass:[UIWindowScene class]]) {
				scene = (UIWindowScene *)candidate;
				break;
			}
		}
	}
	if (scene == nil && base == nil) {
		/* SpringBoard's window/scene is not up yet: try again shortly */
		mic_ui_retry_show();
		return;
	}
	gMicPreviousKeyWindow = base;
	if (scene != nil) {
		window = [[UIWindow alloc] initWithWindowScene:scene];
	} else {
		window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	}
	window.frame = [UIScreen mainScreen].bounds;
	window.windowLevel = UIWindowLevelAlert + 100;
	window.backgroundColor = [UIColor blackColor];
	gMicTestWindow = window;
	controller = [[HKMicTestController alloc] init];
	gMicTestController = controller;
	window.rootViewController = controller;
	window.hidden = NO;
	[window makeKeyAndVisible];
	(void)controller.view;          /* make sure the labels exist before the first source starts */
	[controller selectSource:HAKIOS_MIC_MAIN];
}
