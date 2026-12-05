// driver_host.cpp

#include "driver_host.hpp"

#include <chrono>

#include <aclapi.h>

#include "security_attributes.hpp"
#include "notify_icon.hpp"

namespace px4 {

DriverHost::DriverHost()
	: mutex_(nullptr),
	running_event_(nullptr),
	startup_event_(nullptr)
{
	configs_.Load(px4::util::path::GetFileBase() + L".ini");

	dev_defs_.Load(configs_);
}

DriverHost::~DriverHost()
{
	if (running_event_) {
		ResetEvent(running_event_);
		CloseHandle(running_event_);
	}

	card_server_.reset();
	stream_server_.reset();
	ctrl_server_.reset();
	device_manager_.reset();

	if (startup_event_)
		CloseHandle(startup_event_);

	if (mutex_) {
		ReleaseMutex(mutex_);
		CloseHandle(mutex_);
	}
}

void DriverHost::Run()
{
	{
		SecurityAttributes sa(MUTEX_ALL_ACCESS);
		mutex_ = CreateMutexW(sa.Get(), FALSE, L"Global\\DriverHost_PX4_Mutex");
	}

	if (!mutex_)
		throw DriverHostError("px4::DriverHost::Run: CreateMutexW() failed.");

	// 旧ホストが終了処理中の間に起動された場合は、ミューテックス解放を待って引き継ぐ
	const auto mutex_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (true) {
		DWORD wait_result = WaitForSingleObject(mutex_, 50);
		if (wait_result == WAIT_OBJECT_0 || wait_result == WAIT_ABANDONED)
			break;

		if (wait_result != WAIT_TIMEOUT) {
			CloseHandle(mutex_);
			mutex_ = nullptr;
			throw DriverHostError("px4::DriverHost::Run: WaitForSingleObject() failed.");
		}

		// 既に通常稼働中のホストが存在する場合は、多重起動として終了する
		// StartupEvent はクライアントがハンドルを保持し得るため、ホスト専用の稼働イベントで判定する
		HANDLE existing_event = OpenEventW(SYNCHRONIZE, FALSE, L"Global\\DriverHost_PX4_RunningEvent");
		if (existing_event) {
			DWORD event_state = WaitForSingleObject(existing_event, 0);
			CloseHandle(existing_event);
			if (event_state == WAIT_OBJECT_0) {
				CloseHandle(mutex_);
				mutex_ = nullptr;
				return;
			}
		}

		if (std::chrono::steady_clock::now() >= mutex_deadline) {
			CloseHandle(mutex_);
			mutex_ = nullptr;
			return;
		}
	}

	{
		SecurityAttributes sa(EVENT_ALL_ACCESS);
		running_event_ = CreateEventW(sa.Get(), TRUE, FALSE, L"Global\\DriverHost_PX4_RunningEvent");
	}

	if (!running_event_) {
		ReleaseMutex(mutex_);
		CloseHandle(mutex_);
		mutex_ = nullptr;
		throw DriverHostError("px4::DriverHost::Run: CreateEventW(\"DriverHost_PX4_RunningEvent\") failed.");
	}

	ResetEvent(running_event_);

	{
		SecurityAttributes sa(EVENT_ALL_ACCESS);
		startup_event_ = CreateEventW(sa.Get(), TRUE, FALSE, L"Global\\DriverHost_PX4_StartupEvent");
	}

	if (!startup_event_) {
		ResetEvent(running_event_);
		CloseHandle(running_event_);
		running_event_ = nullptr;
		ReleaseMutex(mutex_);
		CloseHandle(mutex_);
		mutex_ = nullptr;
		throw DriverHostError("px4::DriverHost::Run: CreateEventW() failed.");
	}

	ResetEvent(startup_event_);

	device_manager_.reset(new px4::DeviceManager(dev_defs_, receiver_manager_));

	ctrl_server_.reset(new px4::CtrlServer(receiver_manager_));
	stream_server_.reset(new px4::StreamServer(receiver_manager_));
	card_server_.reset(new px4::CardServer(*device_manager_, receiver_manager_));

	if (!ctrl_server_->Start())
		throw DriverHostError("px4::DriverHost::Run: CtrlServer::Start() failed.");
	if (!stream_server_->Start())
		throw DriverHostError("px4::DriverHost::Run: StreamServer::Start() failed.");
	/* カード用パイプだけの障害で既存の TS 受信を停止させない */
	card_server_->Start();

	SetEvent(running_event_);
	SetEvent(startup_event_);

	std::unique_ptr<NotifyIcon> ni(new NotifyIcon(L"ICON1", L"PX4 Device Driver"));
	int n = 0;

	while (true) {
		Sleep(5000);
		if (!ctrl_server_->GetActiveConnectionCount() &&
			!stream_server_->GetActiveConnectionCount() &&
			!card_server_->GetActiveConnectionCount())
			n++;
		else
			n = 0;

		if (n >= 3) {
			// アイドル判定と新規接続の受付停止を各サーバーのロック下で確定させ、直前の滑り込みオープンを防ぐ
			if (!ctrl_server_->BeginShutdownIfIdle()) {
				n = 0;
				continue;
			}
			if (!stream_server_->BeginShutdownIfIdle()) {
				ctrl_server_->CancelShutdown();
				n = 0;
				continue;
			}
			if (!card_server_->BeginShutdownIfIdle()) {
				stream_server_->CancelShutdown();
				ctrl_server_->CancelShutdown();
				n = 0;
				continue;
			}
			break;
		}
	}

	// 終了開始時点で稼働イベントと起動イベントを閉じ、後続の起動・オープン要求が旧ホストを稼働中と誤認しないようにする
	ResetEvent(running_event_);
	CloseHandle(running_event_);
	running_event_ = nullptr;

	CloseHandle(startup_event_);
	startup_event_ = nullptr;

	card_server_.reset();
	stream_server_.reset();
	ctrl_server_.reset();
	device_manager_.reset();

	ni.reset();

	ReleaseMutex(mutex_);
	CloseHandle(mutex_);
	mutex_ = nullptr;
}

} // namespace px4
