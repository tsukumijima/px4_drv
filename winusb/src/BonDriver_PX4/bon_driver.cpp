// bon_driver.cpp

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <map>
#include <stdexcept>
#include <thread>

#include <windows.h>
#include <aclapi.h>
#include <shlwapi.h>

#include "bon_driver.hpp"
#include "config.hpp"
#include "chset.hpp"
#include "security_attributes.hpp"
#include "pipe_client.hpp"
#include "command.hpp"
#include "util.hpp"
#include "../../../driver/isdbc_channel.h"

namespace px4 {

BonDriver::BonDriver() noexcept
	: mtx_(),
	driver_host_path_(),
	configs_(),
	name_(),
	systems_(px4::SystemType::UNSPECIFIED),
	chset_(),
	receivers_(),
	lnb_power_(false),
	lnb_power_state_(false),
	pipe_timeout_(2000),
	tune_timeout_(5000),
	ctrl_client_(nullptr),
	data_pipe_(nullptr),
	open_(FALSE),
	space_(0),
	ch_(0),
	display_error_message_(false),
	stream_mtx_(),
	ioq_(nullptr),
	iorp_(*this),
	current_ofs_(0),
	quit_event_(nullptr)
{

}

BonDriver::~BonDriver()
{
	CloseTuner();
	Term();
}

bool BonDriver::Init()
{
	try {
		const std::wstring &dir_path = px4::util::path::GetDir();

		if (!configs_.Load(px4::util::path::GetFileBase() + L".ini"))
			return false;

		std::size_t num_packets = 1024;
		std::uintptr_t max_buffers = 64, min_buffers = 4;
		int data_ignore_count = 1;

		if (configs_.Exists(L"BonDriver")) {
			const px4::Config &bon_config = configs_.Get(L"BonDriver");
			const std::wstring &mode = bon_config.Get(L"System", L"ISDB-T");
			WCHAR path[MAX_PATH];

			if (!px4::util::ParseSystemStr(mode, systems_))
				return false;

			driver_host_path_ = bon_config.Get(L"DriverHostPath", dir_path + L"DriverHost_PX4.exe");
			if (PathIsRelativeW(driver_host_path_.c_str()) && PathCanonicalizeW(path, (dir_path + driver_host_path_).c_str()))
				driver_host_path_ = path;

			name_ = bon_config.Get(L"Name", L"PX4");

			try {
				pipe_timeout_ = px4::util::wtoui32(bon_config.Get(L"PipeConnectTimeout"));
			} catch (const std::out_of_range &) {}

			try {
				tune_timeout_ = px4::util::wtoui32(bon_config.Get(L"TuneTimeout"));
			} catch (const std::out_of_range &) {}

			try {
				num_packets = px4::util::wtoui(bon_config.Get(L"NumberOfPacketsPerBuffer"));
				if (num_packets <= 0)
					return false;
			} catch (const std::out_of_range &) {}

			try {
				max_buffers = px4::util::wtoui(bon_config.Get(L"MaximumNumberOfBuffers"));
				if (max_buffers <= 0)
					return false;
			} catch (const std::out_of_range &) {}

			try {
				min_buffers = px4::util::wtoui(bon_config.Get(L"MinimumNumberOfBuffers"));
				if (min_buffers <= 0)
					return false;
			} catch (const std::out_of_range &) {}

			if (max_buffers < min_buffers)
				return false;

			try {
				data_ignore_count = px4::util::wtoi(bon_config.Get(L"NumberOfBuffersToIgnoreAfterPurge"));
				if (data_ignore_count < 0)
					return false;
			} catch (const std::out_of_range &) {}

			try {
				int display_error_message = px4::util::wtoi(bon_config.Get(L"DisplayErrorMessage"));
				if (display_error_message == 1) {
					display_error_message_ = true;
				}
			} catch (const std::out_of_range &) {}
		} else {
			systems_ = px4::SystemType::ISDB_T;
			driver_host_path_ = dir_path + L"DriverHost_PX4.exe";
			name_ = L"PX4";
		}

		if ((systems_ & px4::SystemType::ISDB_T) == px4::SystemType::ISDB_T) {
			px4::ChannelSet chset_t;
			bool result;

			try {
				std::wstring chset_path = configs_.Get(L"BonDriver.ISDB-T").Get(L"ChSetPath");
				WCHAR path[MAX_PATH];

				if (PathIsRelativeW(chset_path.c_str()) && PathCanonicalizeW(path, (dir_path + chset_path).c_str()))
					chset_path = path;

				result = chset_t.Load(chset_path, px4::SystemType::ISDB_T);
			} catch (const std::out_of_range&) {
				result = false;
			}

			if (!result) {
				chset_t.Clear();
				result = chset_t.Load(dir_path + L"BonDriver_PX4-T.ChSet.txt", px4::SystemType::ISDB_T);
			}

			if (result)
				chset_.Merge(chset_t);
		}

		if ((systems_ & px4::SystemType::ISDB_S) == px4::SystemType::ISDB_S) {
			px4::ChannelSet chset_s;
			bool result;

			try {
				auto &config = configs_.Get(L"BonDriver.ISDB-S");

				try {
					lnb_power_ = !!px4::util::wtoi(config.Get(L"LNBPower"));
				} catch (const std::out_of_range &) {}

				std::wstring chset_path = config.Get(L"ChSetPath");
				WCHAR path[MAX_PATH];

				if (PathIsRelativeW(chset_path.c_str()) && PathCanonicalizeW(path, (dir_path + chset_path).c_str()))
					chset_path = path;

				result = chset_s.Load(chset_path, px4::SystemType::ISDB_S);
			} catch (const std::out_of_range&) {
				result = false;
			}

			if (!result) {
				chset_s.Clear();
				result = chset_s.Load(dir_path + L"BonDriver_PX4-S.ChSet.txt", px4::SystemType::ISDB_S);
			}

			if (result)
				chset_.Merge(chset_s);
		}

		if ((systems_ & px4::SystemType::ISDB_C) == px4::SystemType::ISDB_C) {
			px4::ChannelSet chset_c;
			bool result;

			try {
				std::wstring chset_path = configs_.Get(L"BonDriver.ISDB-C").Get(L"ChSetPath");
				WCHAR path[MAX_PATH];

				if (PathIsRelativeW(chset_path.c_str()) && PathCanonicalizeW(path, (dir_path + chset_path).c_str()))
					chset_path = path;

				result = chset_c.Load(chset_path, px4::SystemType::ISDB_C);
			} catch (const std::out_of_range&) {
				result = false;
			}

			if (!result) {
				chset_c.Clear();
				result = chset_c.Load(dir_path + L"BonDriver_PX4-C.ChSet.txt", px4::SystemType::ISDB_C);
			}

			if (result)
				chset_.Merge(chset_c);
		}

		if ((systems_ & px4::SystemType::J83B) == px4::SystemType::J83B) {
			px4::ChannelSet chset_j;
			bool result;

			try {
				std::wstring chset_path = configs_.Get(L"BonDriver.J.83B").Get(L"ChSetPath");
				WCHAR path[MAX_PATH];

				if (PathIsRelativeW(chset_path.c_str()) && PathCanonicalizeW(path, (dir_path + chset_path).c_str()))
					chset_path = path;

				result = chset_j.Load(chset_path, px4::SystemType::J83B);
			} catch (const std::out_of_range&) {
				result = false;
			}

			if (!result) {
				chset_j.Clear();
				result = chset_j.Load(dir_path + L"BonDriver_PX4-J83B.ChSet.txt", px4::SystemType::J83B);
			}

			if (result)
				chset_.Merge(chset_j);
		}

		receivers_.Load(configs_);

		quit_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
		if (!quit_event_)
			return false;

		ioq_.reset(new px4::IoQueue(px4::IoQueue::IoOperation::READ, iorp_, 188 * num_packets, max_buffers, min_buffers, data_ignore_count));
	} catch (const std::runtime_error &e) {
		if (display_error_message_) MessageBoxA(nullptr, e.what(), "BonDriver_PX4 (BonDriver::Init)", MB_OK);
		return false;
	} catch (...) {
		if (display_error_message_) MessageBoxA(nullptr, "Fatal error!", "BonDriver_PX4 (BonDriver::Init)", MB_OK);
		return false;
	}

	return true;
}

void BonDriver::Term() noexcept
{
	ioq_.reset();

	if (quit_event_) {
		CloseHandle(quit_event_);
		quit_event_ = nullptr;
	}
}

const BOOL BonDriver::OpenTuner()
{
	BOOL ret = TRUE;
	std::lock_guard<std::mutex> lock(mtx_);

	if (open_)
		return TRUE;

	try {
		// CloseTuner() が残した終了通知を消し、新しい読み出しワーカーだけを動かす
		if (!ResetEvent(quit_event_))
			throw BonDriverError("BonDriver::OpenTuner: ResetEvent() failed.");

		std::chrono::steady_clock::time_point retry_deadline;
		bool has_launched_host = false;
		bool retried = false;

		auto is_host_running = []() -> bool {
			HANDLE running_event = OpenEventW(SYNCHRONIZE, FALSE, L"Global\\DriverHost_PX4_RunningEvent");
			if (!running_event)
				return false;
			DWORD state = WaitForSingleObject(running_event, 0);
			CloseHandle(running_event);
			return (state == WAIT_OBJECT_0);
		};

		auto get_pipe_timeout = [&](std::uint32_t &timeout_out, bool allow_after_deadline) -> bool {
			if (!retried) {
				// 正常な初回オープンでは従来の PipeConnectTimeout をそのまま適用する
				timeout_out = pipe_timeout_;
				return true;
			}
			// 再試行時に 0 を渡すと PipeClient 内の再試行で期限管理が効かないため、サーバー既定の 2000ms へ展開する
			long long configured_ms = (pipe_timeout_ > 0) ? static_cast<long long>(pipe_timeout_) : 2000LL;
			auto now = std::chrono::steady_clock::now();
			if (now >= retry_deadline) {
				if (!allow_after_deadline)
					return false;
				// 期限超過後の空きパイプ確認でも無期限待機 (NMPWAIT_WAIT_FOREVER 等) にならないよう有限上限を設ける
				timeout_out = static_cast<std::uint32_t>((std::min<long long>)(configured_ms, 2000LL));
				return true;
			}
			auto remain_us = std::chrono::duration_cast<std::chrono::microseconds>(retry_deadline - now).count();
			long long remain_ms = (remain_us + 999) / 1000;
			timeout_out = static_cast<std::uint32_t>((std::min<long long>)(remain_ms, configured_ms));
			return true;
		};

		auto can_retry_host_shutdown = [&]() -> bool {
			// 自分が起動した新ホストが稼働完了した後の失敗は再試行しない
			// 一方、別クライアントが古い StartupEvent を握ったまま新ホストが起動途中の間は期限内で待機する
			if (has_launched_host && is_host_running())
				return false;

			auto now = std::chrono::steady_clock::now();
			if (!retried) {
				// 旧ホスト終了との競合を検出した時点から再接続の 10 秒期限を計測する
				retry_deadline = now + std::chrono::seconds(10);
				retried = true;
			} else if (now >= retry_deadline) {
				return false;
			}

			// 旧ホスト終了の途中に当たった接続失敗は、ブロッキング通信を避けてパイプを即座に閉じてから再試行する
			if (data_pipe_)
				data_pipe_.reset();
			ctrl_client_.ClearPipe();

			auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(retry_deadline - now);
			std::this_thread::sleep_for((std::min)(std::chrono::milliseconds(50), remain));
			return (std::chrono::steady_clock::now() < retry_deadline);
		};

		while (true) {
			HANDLE startup_event;
			DWORD st;

			{
				SecurityAttributes sa(EVENT_ALL_ACCESS);
				startup_event = CreateEventW(sa.Get(), TRUE, FALSE, L"Global\\DriverHost_PX4_StartupEvent");
			}

			if (!startup_event) {
				throw BonDriverError("BonDriver::OpenTuner: CreateEventW(\"DriverHost_PX4_StartupEvent\") failed.");
			}

			bool should_launch = (GetLastError() != ERROR_ALREADY_EXISTS);
			if (!should_launch && retried && !has_launched_host && !is_host_running()) {
				// 他クライアントが旧ホストの StartupEvent を保持していても、稼働中ホストがなければ新ホストを起動する
				should_launch = true;
			}

			if (should_launch) {
				STARTUPINFO si;
				PROCESS_INFORMATION pi;

				memset(&si, 0, sizeof(si));
				si.cb = sizeof(si);
				memset(&pi, 0, sizeof(pi));

				if (!CreateProcessW(driver_host_path_.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
					CloseHandle(startup_event);
					throw BonDriverError("BonDriver::OpenTuner: CreateProcessW() failed.");
				}

				has_launched_host = true;
				CloseHandle(pi.hThread);
				CloseHandle(pi.hProcess);
			}

			DWORD wait_ms = 10000;
			if (retried) {
				auto now = std::chrono::steady_clock::now();
				wait_ms = 0;
				if (now < retry_deadline) {
					auto remain_us = std::chrono::duration_cast<std::chrono::microseconds>(retry_deadline - now).count();
					wait_ms = static_cast<DWORD>((remain_us + 999) / 1000);
				}
			}

			st = WaitForSingleObject(startup_event, wait_ms);
			CloseHandle(startup_event);

			if (st != WAIT_OBJECT_0)
				throw BonDriverError("BonDriver::OpenTuner: WaitForSingleObject() failed.");

			std::unique_ptr<px4::PipeClient> ctrl_pipe(new px4::PipeClient());
			px4::PipeClient::PipeClientConfig ctrl_pipe_config;
			px4::command::ReceiverInfo ri_res;

			ctrl_pipe_config.stream_read = false;

			if (!get_pipe_timeout(ctrl_pipe_config.timeout, false) || !ctrl_pipe->Connect(L"px4_ctrl_pipe", ctrl_pipe_config, nullptr)) {
				if (can_retry_host_shutdown())
					continue;
				throw BonDriverError("BonDriver::OpenTuner: control pipe: cannot connect.");
			}

			ctrl_client_.SetPipe(ctrl_pipe);

			bool receiver_opened = false;
			bool ctrl_pipe_failed = false;

			try {
				for (std::size_t i = 0; ; i++) {
					const px4::command::ReceiverInfo &ri = receivers_.Get(i);

					if (ctrl_client_.Open(ri, systems_, &ri_res)) {
						receiver_opened = true;
						break;
					}
					if (ctrl_client_.LastCallFailedByPipe()) {
						ctrl_pipe_failed = true;
						break;
					}
				}
			} catch (const std::out_of_range &) {
			}

			if (!receiver_opened) {
				if (ctrl_pipe_failed) {
					if (can_retry_host_shutdown())
						continue;
					throw BonDriverError("BonDriver::OpenTuner: control pipe: command failed.");
				}
				throw BonDriverError("BonDriver::OpenTuner: no receivers available.");
			}

			px4::PipeClient::PipeClientConfig data_pipe_config;

			data_pipe_config.stream_read = true;

			data_pipe_.reset(new px4::PipeClient());

			// 受信機オープンまで成功した後は、期限切れだけでデータパイプ接続を省かずに1回は試みる
			if (!get_pipe_timeout(data_pipe_config.timeout, true) || !data_pipe_->Connect(L"px4_data_pipe", data_pipe_config, nullptr)) {
				if (can_retry_host_shutdown())
					continue;
				throw BonDriverError("BonDriver::OpenTuner: data pipe: cannot connect.");
			}

			px4::command::DataCmd data_cmd;
			std::size_t ret_size;

			data_cmd.cmd = px4::command::DataCmdCode::SET_DATA_ID;
			data_cmd.data_id = ri_res.data_id;

			if (!data_pipe_->Write(&data_cmd, sizeof(data_cmd), ret_size)) {
				if (can_retry_host_shutdown())
					continue;
				throw BonDriverError("BonDriver::OpenTuner: command failed.");
			}

			if (!ctrl_client_.SetCapture(true)) {
				if (ctrl_client_.LastCallFailedByPipe() && can_retry_host_shutdown())
					continue;
				throw BonDriverError("BonDriver::OpenTuner: command failed.");
			}

			break;
		}

		ioq_->Start();

		open_ = TRUE;
	} catch (const std::exception &e) {
		ret = FALSE;
		if (display_error_message_) MessageBoxA(nullptr, e.what(), "BonDriver_PX4 (BonDriver::OpenTuner)", MB_OK | MB_ICONERROR);
	} catch (...) {
		ret = FALSE;
		if (display_error_message_) MessageBoxA(nullptr, "Fatal error!", "BonDriver_PX4 (BonDriver::OpenTuner)", MB_OK | MB_ICONERROR);
	}

	if (!open_) {
		if (data_pipe_) {
			SetEvent(quit_event_);
			ioq_->Stop();
			data_pipe_.reset();
		}

		// サーバー側はパイプ切断時に受信機を解放するため、失敗後の後始末で応答待ちの Close() は送らない
		ctrl_client_.ClearPipe();
	}

	return ret;
}

void BonDriver::CloseTuner()
{
	std::lock_guard<std::mutex> lock(mtx_);

	if (!open_)
		return;

	if (data_pipe_) {
		SetEvent(quit_event_);
		ioq_->Stop();
		data_pipe_.reset();
	}

	if (lnb_power_state_) {
		ctrl_client_.SetLnbVoltage(0);
		lnb_power_state_ = false;
	}

	ctrl_client_.Close();
	ctrl_client_.ClearPipe();

	space_ = 0;
	ch_ = 0;

	open_ = FALSE;

	return;
}

const BOOL BonDriver::SetChannel(const BYTE bCh)
{
	return SetChannel(0, bCh);
}

const float BonDriver::GetSignalLevel(void)
{
	std::lock_guard<std::mutex> lock(mtx_);

	if (!open_)
		return 0.0f;

	px4::command::StatSet stat_set;

	stat_set.num = 1;
	stat_set.data[0].type = px4::command::StatType::CNR;
	stat_set.data[0].value = 0;

	if (!ctrl_client_.ReadStats(stat_set))
		return 0.0f;

	return static_cast<float>(stat_set.data[0].value) / 1000.0f;
}

const DWORD BonDriver::WaitTsStream(const DWORD dwTimeOut)
{
	return (ioq_->WaitDataBuffer(std::chrono::milliseconds((dwTimeOut == INFINITE) ? 5000 : dwTimeOut))) ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

const DWORD BonDriver::GetReadyCount(void)
{
	return static_cast<::DWORD>(ioq_->GetDataBufferCount() + (ioq_->HaveReadingBuffer() ? 1 : 0));
}

const BOOL BonDriver::GetTsStream(BYTE *pDst, DWORD *pdwSize, DWORD *pdwRemain)
{
	BYTE *src;

	if (!pDst)
		return FALSE;

	// コピー型はコピー先の容量を受け取らないため、他の BonDriver と同じくポインター型で取り出した1つのバッファー分をコピーする
	if (!GetTsStream(&src, pdwSize, pdwRemain))
		return FALSE;

	std::memcpy(pDst, src, *pdwSize);

	return TRUE;
}

const BOOL BonDriver::GetTsStream(BYTE **ppDst, DWORD *pdwSize, DWORD *pdwRemain)
{
	if (!ppDst || !pdwSize)
		return FALSE;

	std::size_t size, remain;

	if (!ioq_->ReadBuffer(reinterpret_cast<void **>(ppDst), size, remain, false))
		return FALSE;

	*pdwSize = static_cast<::DWORD>(size);
	if (pdwRemain)
		*pdwRemain = static_cast<::DWORD>(remain);

	return TRUE;
}

void BonDriver::PurgeTsStream(void)
{
	{
		px4::command::DataCmd data_cmd;
		std::size_t ret_size;
		std::lock_guard<std::mutex> lock(mtx_);

		data_cmd.cmd = px4::command::DataCmdCode::PURGE;
		data_pipe_->Write(&data_cmd, sizeof(data_cmd), ret_size);
	}

	ioq_->PurgeDataBuffer();
	return;
}

void BonDriver::Release(void)
{
	delete this;
}

LPCTSTR BonDriver::GetTunerName(void)
{
	return name_.c_str();
}

const BOOL BonDriver::IsTunerOpening(void)
{
	return open_;
}

LPCTSTR BonDriver::EnumTuningSpace(const DWORD dwSpace)
{
	try {
		return chset_.GetSpaceName(dwSpace).c_str();
	} catch (const std::out_of_range&) {
		return nullptr;
	}
}

LPCTSTR BonDriver::EnumChannelName(const DWORD dwSpace, const DWORD dwChannel)
{
	try {
		return chset_.GetChannel(dwSpace, dwChannel).name.c_str();
	} catch (const std::out_of_range&) {
		return nullptr;
	}
}

const BOOL BonDriver::SetChannel(const DWORD dwSpace, const DWORD dwChannel)
{
	if (!open_)
		return FALSE;

	if (!chset_.ExistsChannel(dwSpace, dwChannel))
		return FALSE;

	const px4::ChannelSet::ChannelInfo &channel = chset_.GetChannel(dwSpace, dwChannel);
	px4::SystemType system = chset_.GetSpaceSystem(dwSpace);
	std::uint32_t real_freq, num_param = 0;

	switch (system) {
	case px4::SystemType::ISDB_T:
		if ((channel.ptx_ch >= 3 && channel.ptx_ch <= 12) || (channel.ptx_ch >= 22 && channel.ptx_ch <= 62)) {
			// CATV C13-22ch, C23-63ch
			real_freq = 93143 + (channel.ptx_ch * 6000);

			if (channel.ptx_ch == 12)
				real_freq += 2000;
		} else if (channel.ptx_ch >= 63 && channel.ptx_ch <= 112) {
			// UHF 13-62ch
			real_freq = 95143 + (channel.ptx_ch * 6000);
		} else {
			// unknown channel
			return FALSE;
		}

		break;

	case px4::SystemType::ISDB_S:
		if (channel.ptx_ch <= 11) {
			// BS
			real_freq = 1049480 + (channel.ptx_ch * 38360);
		} else if (channel.ptx_ch <= 23) {
			// CS 110
			real_freq = 1613000 + ((channel.ptx_ch - 12) * 40000);
		} else {
			// unknown channel
			return FALSE;
		}

		num_param = 1;

		break;

	case px4::SystemType::ISDB_C:
	{
		// 物理チャンネル番号から中心周波数への変換は、Linux 版と isdbc_channel.h で共有する
		int khz = isdbc_channel_to_khz(static_cast<int>(channel.ptx_ch));

		if (khz < 0) {
			// unknown channel
			return FALSE;
		}

		real_freq = static_cast<std::uint32_t>(khz);
		num_param = 1;

		break;
	}

	case px4::SystemType::J83B:
		// J.83 Annex B (スカパー！プレミアムサービス光) は、ChSet に中心周波数 (kHz) を書く
		real_freq = channel.freq;

		break;

	default:
		// unknown system
		return FALSE;
	}

	/*
	 * CtrlCmdClient::SetParams() は固定長の ParameterSet を値でコピーするため、
	 * params を使わない地上波でも構造体1個分を確保しないと末尾を範囲外参照する
	 * 使わない領域もそのまま送るので、確保した時点で0で埋めておく
	 */
	px4::command::ParameterSet *param_set = reinterpret_cast<px4::command::ParameterSet*>(new std::uint8_t[std::max<std::size_t>(sizeof(*param_set), sizeof(*param_set) - sizeof(param_set->params) + (sizeof(param_set->params[0]) * num_param))]());

	param_set->system = system;
	param_set->freq = real_freq;
	param_set->num = num_param;

	if (system == px4::SystemType::ISDB_S && num_param) {
		param_set->params[0].type = px4::command::ParameterType::STREAM_ID;
		param_set->params[0].value = channel.tsid;
	}

	if (system == px4::SystemType::ISDB_C) {
		param_set->params[0].type = px4::command::ParameterType::TSMF_STREAM;
		param_set->params[0].value = channel.tsmf_stream;
	}

	bool ret = true;

	try {
		std::lock_guard<std::mutex> lock(mtx_);

		if (lnb_power_) {
			if (system == px4::SystemType::ISDB_S) {
				if (!lnb_power_state_) {
					ret = ctrl_client_.SetLnbVoltage(15);
					lnb_power_state_ = true;
				}
			} else if (lnb_power_state_) {
				ret = ctrl_client_.SetLnbVoltage(0);
				lnb_power_state_ = false;
			}
		}

		if (ret) {
			ret = ctrl_client_.SetParams(*param_set);
			if (ret)
				ret = ctrl_client_.Tune(tune_timeout_);
		}
	} catch (const std::exception &e) {
		if (display_error_message_) MessageBoxA(nullptr, e.what(), "BonDriver_PX4 (BonDriver::SetChannel)", MB_OK | MB_ICONERROR);
	} catch (...) {
		if (display_error_message_) MessageBoxA(nullptr, "Fatal error!", "BonDriver_PX4 (BonDriver::SetChannel)", MB_OK | MB_ICONERROR);
	}

	delete[] reinterpret_cast<std::uint8_t*>(param_set);

	// TSMF で選んだ TS は毎秒数十 KB のことがあり、バッファーが埋まるまで待つと最初のデータまで数秒かかるため、ISDB-C だけ 200ms で途中まででも渡す
	// 地デジや BS/CS は 192KB を 0.1 秒前後で埋めるので、従来どおり埋まるまで待つ
	ioq_->SetReadFlushInterval(std::chrono::milliseconds((system == px4::SystemType::ISDB_C) ? 200 : 0));
	PurgeTsStream();

	if (ret) {
		// succeeded
		space_ = dwSpace;
		ch_ = dwChannel;
	}

	return !!ret;
}

const DWORD BonDriver::GetCurSpace(void)
{
	return space_;
}

const DWORD BonDriver::GetCurChannel(void)
{
	return ch_;
}

bool BonDriver::ReadProvider::Start()
{
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
	return true;
}

void BonDriver::ReadProvider::Stop()
{
	return;
}

bool BonDriver::ReadProvider::Do(void *buf, std::size_t &size)
{
	return parent_.data_pipe_->Read(buf, size, size, parent_.quit_event_);
}

} // namespace px4

#pragma warning(disable: 4273)
extern "C" IBonDriver* CreateBonDriver()
{
	try {
		auto bon = new px4::BonDriver();

		if (!bon)
			return nullptr;

		if (!bon->Init()) {
			delete bon;
			return nullptr;
		}

		return bon;
	} catch (const std::exception &e) {
		MessageBoxA(nullptr, e.what(), "BonDriver_PX4 (CreateBonDriver)", MB_ICONERROR | MB_OK);
		return nullptr;
	} catch (...) {
		MessageBoxA(nullptr, "Fatal error!", "BonDriver_PX4 (CreateBonDriver)", MB_ICONERROR | MB_OK);
		return nullptr;
	}
}
#pragma warning(default: 4273)
