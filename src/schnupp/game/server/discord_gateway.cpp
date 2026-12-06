#include "discord_gateway.h"

#include <base/detect.h>
#include <base/log.h>
#include <base/secure.h>
#include <base/str.h>

#include <engine/shared/json.h>
#include <engine/shared/jsonwriter.h>

#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <string_view>
#include <thread>

namespace
{
	using namespace std::chrono_literals;
	using TClock = std::chrono::steady_clock;
	constexpr size_t MAX_MESSAGE_SIZE = 4 * 1024 * 1024;
	constexpr auto IO_INTERVAL = 20ms;
	constexpr std::string_view DEFAULT_HOST = "gateway.discord.gg";

	const char *StringField(const json_value *pObject, const char *pField)
	{
		const auto *pValue = json_object_get(pObject, pField);
		return pValue->type == json_string ? json_string_get(pValue) : "";
	}

	// RFC 6455 uses SHA-1 over the 24-character client key and 36-byte GUID.
	// The fixed-length input takes two SHA-1 blocks, including the padding.
	std::string UpgradeAccept(const char *pKey)
	{
		const std::string Input = std::string(pKey) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
		std::array<unsigned char, 128> aInput{};
		std::copy(Input.begin(), Input.end(), aInput.begin());
		aInput[60] = 0x80;
		aInput[126] = 480 >> 8;
		aInput[127] = 480 & 0xff;
		std::array<uint32_t, 5> aHash{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
		for(size_t Offset = 0; Offset < aInput.size(); Offset += 64)
		{
			std::array<uint32_t, 80> aWords{};
			for(size_t i = 0; i < 64; ++i)
				aWords[i / 4] = (aWords[i / 4] << 8) | aInput[Offset + i];
			for(size_t i = 16; i < aWords.size(); ++i)
				aWords[i] = std::rotl(aWords[i - 3] ^ aWords[i - 8] ^ aWords[i - 14] ^ aWords[i - 16], 1);
			auto [A, B, C, D, E] = aHash;
			for(size_t i = 0; i < aWords.size(); ++i)
			{
				constexpr uint32_t aConstants[] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
				const uint32_t F = i < 20            ? ((B & C) | (~B & D)) :
						   i >= 40 && i < 60 ? ((B & C) | (B & D) | (C & D)) :
								       (B ^ C ^ D);
				const uint32_t Next = std::rotl(A, 5) + F + E + aConstants[i / 20] + aWords[i];
				E = D;
				D = C;
				C = std::rotl(B, 30);
				B = A;
				A = Next;
			}
			aHash[0] += A;
			aHash[1] += B;
			aHash[2] += C;
			aHash[3] += D;
			aHash[4] += E;
		}
		unsigned char aDigest[20];
		for(size_t i = 0; i < sizeof(aDigest); ++i)
			aDigest[i] = static_cast<unsigned char>(aHash[i / 4] >> (24 - 8 * (i % 4)));
		char aAccept[29];
		str_base64(aAccept, sizeof(aAccept), aDigest, sizeof(aDigest));
		return aAccept;
	}

	std::string_view Trim(std::string_view Text)
	{
		const auto Begin = Text.find_first_not_of(" \t");
		return Begin == Text.npos ? std::string_view{} : Text.substr(Begin, Text.find_last_not_of(" \t") - Begin + 1);
	}

	bool CheckUpgrade(std::string_view Headers, const std::string &Accept)
	{
		const auto StatusEnd = Headers.find("\r\n");
		if(StatusEnd == Headers.npos ||
			!(Headers.starts_with("HTTP/1.1 101 ") || Headers.substr(0, StatusEnd) == "HTTP/1.1 101"))
			return false;
		Headers.remove_prefix(StatusEnd + 2);
		bool Upgraded = false;
		bool ConnectionUpgrade = false;
		bool Accepted = false;
		while(!Headers.empty())
		{
			const size_t End = Headers.find("\r\n");
			const auto Line = Headers.substr(0, End);
			const auto Separator = Line.find(':');
			if(Separator == Line.npos)
				break;
			const std::string Name(Line.substr(0, Separator));
			auto Value = Trim(Line.substr(Separator + 1));
			if(str_comp_nocase(Name.c_str(), "Upgrade") == 0)
				Upgraded = str_comp_nocase(std::string(Value).c_str(), "websocket") == 0;
			else if(str_comp_nocase(Name.c_str(), "Connection") == 0)
			{
				while(!Value.empty())
				{
					const auto Comma = Value.find(',');
					ConnectionUpgrade |= str_comp_nocase(std::string(Trim(Value.substr(0, Comma))).c_str(), "upgrade") == 0;
					if(Comma == Value.npos)
						break;
					Value.remove_prefix(Comma + 1);
				}
			}
			else if(str_comp_nocase(Name.c_str(), "Sec-WebSocket-Accept") == 0)
				Accepted = Value == Accept;
			else if(str_comp_nocase(Name.c_str(), "Sec-WebSocket-Extensions") == 0 ||
				str_comp_nocase(Name.c_str(), "Sec-WebSocket-Protocol") == 0)
				return false;
			if(End == Headers.npos)
				break;
			Headers.remove_prefix(End + 2);
		}
		return Upgraded && ConnectionUpgrade && Accepted;
	}

	class CWebSocket
	{
		char m_aCurlError[CURL_ERROR_SIZE]{};
		std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> m_pCurl{curl_easy_init(), curl_easy_cleanup};
		const std::atomic<bool> &m_Stop;
		TClock::time_point m_ConnectStarted{};
		std::string m_Error;
		std::string m_Buffer;
		std::string m_Fragment;
		bool m_Fragmented = false;

		void CurlError(const char *pOperation, CURLcode Result)
		{
			m_Error = std::string(pOperation) + ": " + curl_easy_strerror(Result);
			if(m_aCurlError[0])
				m_Error += std::string(" (") + m_aCurlError + ")";
		}

		int InvalidFrame(const char *pReason)
		{
			m_Error = pReason;
			return -1;
		}

		bool Send(std::string_view Data)
		{
			const auto Deadline = TClock::now() + 3s;
			// Schannel in cURL 8.8 measures send timeouts from the original
			// transfer start, including writes after CONNECT_ONLY.
			const auto Budget = std::chrono::ceil<std::chrono::milliseconds>(Deadline - m_ConnectStarted).count();
			curl_easy_setopt(m_pCurl.get(), CURLOPT_TIMEOUT_MS, static_cast<long>(std::min<int64_t>(Budget, std::numeric_limits<long>::max())));
			while(!Data.empty() && !m_Stop && TClock::now() < Deadline)
			{
				size_t Sent = 0;
				m_aCurlError[0] = 0;
				const CURLcode Result = curl_easy_send(m_pCurl.get(), Data.data(), Data.size(), &Sent);
				if(Result == CURLE_AGAIN)
					std::this_thread::sleep_for(IO_INTERVAL);
				else if(Result != CURLE_OK || Sent == 0)
				{
					if(Result != CURLE_OK)
						CurlError("write failed", Result);
					else
						m_Error = "socket write made no progress";
					return false;
				}
				Data.remove_prefix(Sent);
			}
			if(!Data.empty())
				m_Error = "socket write deadline exceeded";
			return Data.empty();
		}

		// 1 for bytes received, 0 for would-block, -1 for a closed connection.
		int Receive()
		{
			char aData[8192];
			size_t Received = 0;
			m_aCurlError[0] = 0;
			const CURLcode Result = curl_easy_recv(m_pCurl.get(), aData, sizeof(aData), &Received);
			if(Result == CURLE_AGAIN)
				return 0;
			if(Result != CURLE_OK || Received == 0)
			{
				if(Result != CURLE_OK)
					CurlError("read failed", Result);
				else
					m_Error = "peer closed the transport without a WebSocket close frame";
				return -1;
			}
			m_Buffer.append(aData, Received);
			return 1;
		}

		bool SendFrame(unsigned Opcode, std::string_view Payload)
		{
			if(Payload.size() > 65535)
			{
				m_Error = "outgoing WebSocket frame too large";
				return false;
			}
			std::string Frame;
			Frame.push_back(static_cast<char>(0x80 | Opcode));
			if(Payload.size() < 126)
				Frame.push_back(static_cast<char>(0x80 | Payload.size()));
			else
			{
				Frame.push_back(static_cast<char>(0x80 | 126));
				Frame.push_back(static_cast<char>(Payload.size() >> 8));
				Frame.push_back(static_cast<char>(Payload.size() & 0xff));
			}
			unsigned char aMask[4];
			secure_random_fill(aMask, sizeof(aMask));
			Frame.append(reinterpret_cast<const char *>(aMask), sizeof(aMask));
			for(size_t i = 0; i < Payload.size(); ++i)
				Frame.push_back(static_cast<char>(static_cast<unsigned char>(Payload[i]) ^ aMask[i % sizeof(aMask)]));
			return Send(Frame);
		}

	public:
		explicit CWebSocket(const std::atomic<bool> &Stop) :
			m_Stop(Stop) {}

		const std::string &Error() const { return m_Error; }

		bool Connect(std::string_view Host)
		{
			if(!m_pCurl)
			{
				m_Error = "could not initialize cURL";
				return false;
			}
			const std::string Url = "https://" + std::string(Host) + "/";
			// DDNet's bundled cURL has TLS, but its WebSocket feature is disabled.
			curl_easy_setopt(m_pCurl.get(), CURLOPT_URL, Url.c_str());
			curl_easy_setopt(m_pCurl.get(), CURLOPT_CONNECT_ONLY, 1L);
			curl_easy_setopt(m_pCurl.get(), CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
			curl_easy_setopt(m_pCurl.get(), CURLOPT_SSL_ENABLE_ALPN, 0L);
			curl_easy_setopt(m_pCurl.get(), CURLOPT_CONNECTTIMEOUT_MS, 4000L);
			curl_easy_setopt(m_pCurl.get(), CURLOPT_TIMEOUT_MS, 5000L);
			curl_easy_setopt(m_pCurl.get(), CURLOPT_NOSIGNAL, 1L);
			curl_easy_setopt(m_pCurl.get(), CURLOPT_ERRORBUFFER, m_aCurlError);
			m_ConnectStarted = TClock::now();
			const CURLcode Result = curl_easy_perform(m_pCurl.get());
			if(Result != CURLE_OK)
			{
				CurlError("TCP/TLS connection failed", Result);
				return false;
			}
			unsigned char aNonce[16];
			char aKey[25];
			secure_random_fill(aNonce, sizeof(aNonce));
			str_base64(aKey, sizeof(aKey), aNonce, sizeof(aNonce));
			const std::string Request = "GET /?v=10&encoding=json HTTP/1.1\r\nHost: " + std::string(Host) +
						    "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
						    "User-Agent: DiscordBot (https://ddnet.org, 1.0)\r\nSec-WebSocket-Key: " +
						    aKey + "\r\n\r\n";
			if(!Send(Request))
				return false;
			const auto Deadline = TClock::now() + 5s;
			while(!m_Stop && TClock::now() < Deadline && m_Buffer.size() <= 16384)
			{
				const auto End = m_Buffer.find("\r\n\r\n");
				if(End != m_Buffer.npos)
				{
					const bool Valid = CheckUpgrade(std::string_view(m_Buffer).substr(0, End), UpgradeAccept(aKey));
					m_Buffer.erase(0, End + 4);
					if(!Valid)
						m_Error = "Discord did not accept the WebSocket upgrade";
					return Valid;
				}
				const int Received = Receive();
				if(Received < 0)
					return false;
				if(Received == 0)
					std::this_thread::sleep_for(IO_INTERVAL);
			}
			m_Error = m_Buffer.size() > 16384 ? "WebSocket upgrade response too large" : "WebSocket upgrade response timed out";
			return false;
		}

		bool SendText(std::string_view Text) { return SendFrame(1, Text); }

		int Read(std::string &Text, int &CloseCode)
		{
			for(;;)
			{
				const auto Byte = [&](size_t i) { return static_cast<unsigned char>(m_Buffer[i]); };
				if(m_Buffer.size() >= 2)
				{
					const unsigned Op = Byte(0) & 15;
					const bool Fin = (Byte(0) & 0x80) != 0;
					size_t Length = Byte(1) & 0x7f;
					const size_t Header = Length < 126 ? 2 : Length == 126 ? 4 :
												 10;
					if((Byte(0) & 0x70) || (Byte(1) & 0x80) || (Op >= 8 && (!Fin || Length > 125)))
						return InvalidFrame("invalid WebSocket frame header");
					if(m_Buffer.size() >= Header)
					{
						if(Header > 2)
						{
							Length = 0;
							for(size_t i = 2; i < Header; ++i)
							{
								if(Length > MAX_MESSAGE_SIZE / 256)
									return InvalidFrame("WebSocket frame too large");
								Length = (Length << 8) | Byte(i);
							}
						}
						if(Length > MAX_MESSAGE_SIZE - m_Fragment.size())
							return InvalidFrame("WebSocket message too large");
						if(m_Buffer.size() >= Header + Length)
						{
							const std::string_view Payload(m_Buffer.data() + Header, Length);
							if(Op == 8)
							{
								if(Length >= 2)
									CloseCode = (Byte(Header) << 8) | Byte(Header + 1);
								else if(Length == 1)
									return InvalidFrame("truncated WebSocket close code");
								SendFrame(8, Payload);
								return InvalidFrame("Discord sent a WebSocket close frame");
							}
							if(Op == 9)
							{
								if(!SendFrame(10, Payload))
									return -1;
							}
							else if(Op != 10)
							{
								if(Op != (m_Fragmented ? 0u : 1u))
									return InvalidFrame("unexpected WebSocket data opcode");
								m_Fragment.append(Payload);
								m_Fragmented = !Fin;
							}
							m_Buffer.erase(0, Header + Length);
							if(Op < 8 && Fin)
							{
								Text.swap(m_Fragment);
								m_Fragment.clear();
								return 1;
							}
							// Let timers and shutdown run between control or continuation frames.
							return 0;
						}
					}
				}
				if(m_Stop)
					return -1;
				const int Received = Receive();
				if(Received <= 0)
					return Received;
			}
		}
	};

	std::string ResumeHost(std::string_view Url)
	{
		if(!Url.starts_with("wss://"))
			return std::string(DEFAULT_HOST);
		Url.remove_prefix(6);
		if(Url.ends_with('/'))
			Url.remove_suffix(1);
		if(!Url.ends_with(".discord.gg") || Url.size() > 100 ||
			!std::all_of(Url.begin(), Url.end(), [](char Ch) {
				return (Ch >= 'a' && Ch <= 'z') || (Ch >= '0' && Ch <= '9') || Ch == '.' || Ch == '-';
			}))
			return std::string(DEFAULT_HOST);
		return std::string(Url);
	}

	std::string Authenticate(const std::string &Token, const std::string &Session, int Sequence, bool GuildChat, bool GuildStaff)
	{
		CJsonStringWriter Json;
		Json.BeginObject();
		Json.WriteAttribute("op");
		Json.WriteIntValue(Session.empty() ? 2 : 6);
		Json.WriteAttribute("d");
		Json.BeginObject();
		Json.WriteAttribute("token");
		Json.WriteStrValue(Token.c_str());
		if(Session.empty())
		{
			Json.WriteAttribute("intents");
			Json.WriteIntValue((1 << 12) | (GuildChat ? (1 << 9) | (1 << 15) : 0) | (GuildStaff ? (1 << 0) | (1 << 1) : 0));
			Json.WriteAttribute("properties");
			Json.BeginObject();
			for(const char *pProperty : {"os", "browser", "device"})
			{
				Json.WriteAttribute(pProperty);
				Json.WriteStrValue(str_comp(pProperty, "os") == 0 ? CONF_PLATFORM_STRING : "DDNet");
			}
			Json.EndObject();
		}
		else
		{
			Json.WriteAttribute("session_id");
			Json.WriteStrValue(Session.c_str());
			Json.WriteAttribute("seq");
			Json.WriteIntValue(Sequence);
		}
		Json.EndObject();
		Json.EndObject();
		return Json.GetOutputString();
	}
}

void RunDiscordGateway(const std::string &Token, bool GuildChat, bool GuildStaff, const std::atomic<bool> &Stop, std::atomic<bool> &Ready,
	const std::function<void(const json_value *)> &OnMessage,
	const std::function<void(std::string_view, const json_value *)> &OnStaffEvent,
	const std::function<std::string()> &TakeStaffRequest)
{
	const bool ConfiguredGuildChat = GuildChat;
	std::string Host(DEFAULT_HOST);
	std::string Session;
	int Sequence = -1;
	auto Retry = 5s;
	while(!Stop)
	{
		const auto AttemptStarted = TClock::now();
		CWebSocket Socket(Stop);
		int CloseCode = 0;
		bool ResetSession = false;
		std::string Reason;
		if(Socket.Connect(Host))
		{
			auto HandshakeDeadline = TClock::now() + 15s;
			auto HeartbeatAt = TClock::time_point::max();
			auto HeartbeatInterval = 0ms;
			auto AckDeadline = TClock::time_point::max();
			const auto Heartbeat = [&] {
				if(!Socket.SendText("{\"op\":1,\"d\":" + (Sequence < 0 ? "null" : std::to_string(Sequence)) + "}"))
				{
					Reason = "heartbeat send failed: " + Socket.Error();
					return false;
				}
				HeartbeatAt = TClock::now() + HeartbeatInterval;
				AckDeadline = std::min(AckDeadline, HeartbeatAt);
				return true;
			};
			while(!Stop)
			{
				const auto Now = TClock::now();
				if(!Ready && Now >= HandshakeDeadline)
				{
					Reason = HeartbeatInterval == 0ms ? "timed out waiting for Discord HELLO" : "timed out waiting for Discord READY or RESUMED";
					break;
				}
				if(Now >= AckDeadline)
				{
					Reason = "heartbeat ACK missing after " + std::to_string(HeartbeatInterval.count()) + " ms";
					break;
				}
				if(Now >= HeartbeatAt && !Heartbeat())
					break;
				std::string Text;
				const int Result = Socket.Read(Text, CloseCode);
				if(Result < 0)
					break;
				if(Result == 0)
				{
					if(GuildStaff && Ready)
					{
						const std::string Request = TakeStaffRequest();
						if(!Request.empty() && !Socket.SendText(Request))
						{
							Reason = "could not request staff roles: " + Socket.Error();
							break;
						}
					}
					std::this_thread::sleep_for(IO_INTERVAL);
					continue;
				}
				const std::unique_ptr<json_value, decltype(&json_value_free)> pPacket(JsonParse(Text.data(), Text.size()), json_value_free);
				if(!pPacket || json_object_get(pPacket.get(), "op")->type != json_integer)
					continue;
				const auto *pData = json_object_get(pPacket.get(), "d");
				const auto *pSeq = json_object_get(pPacket.get(), "s");
				if(pSeq->type == json_integer)
					Sequence = json_int_get(pSeq);
				const int Op = json_int_get(json_object_get(pPacket.get(), "op"));
				if(Op == 10)
				{
					const auto *pInterval = json_object_get(pData, "heartbeat_interval");
					const int Interval = pInterval->type == json_integer ? json_int_get(pInterval) : 0;
					if(HeartbeatInterval.count() != 0 || Interval < 1000 || Interval > 300000)
					{
						Reason = HeartbeatInterval != 0ms ? "duplicate Discord HELLO" : "invalid heartbeat interval in Discord HELLO";
						break;
					}
					HeartbeatInterval = std::chrono::milliseconds(Interval);
					HeartbeatAt = Now + std::chrono::milliseconds(secure_rand_below(Interval));
					HandshakeDeadline = Now + 30s;
				if(!Socket.SendText(Authenticate(Token, Session, Sequence, GuildChat, GuildStaff)))
					{
						Reason = "could not send Discord IDENTIFY or RESUME: " + Socket.Error();
						break;
					}
				}
				else if(Op == 11)
					AckDeadline = TClock::time_point::max();
				else if(Op == 1)
				{
					if(HeartbeatInterval == 0ms)
					{
						Reason = "Discord requested a heartbeat before HELLO";
						break;
					}
					if(!Heartbeat())
						break;
				}
				else if(Op == 7 || Op == 9)
				{
					if(Op == 7)
						Reason = "Discord requested a reconnect (opcode 7)";
					else if(pData->type == json_boolean && json_boolean_get(pData))
						Reason = "Discord reported an invalid session (opcode 9, resumable)";
					else
					{
						Reason = "Discord reported an invalid session (opcode 9, identify required)";
						ResetSession = true;
					}
					break;
				}
				else if(Op == 0)
				{
					const std::string_view Event = StringField(pPacket.get(), "t");
					if(Event == "READY" || Event == "INTERACTION_CREATE" ||
						(GuildStaff && (Event == "RESUMED" || Event == "GUILD_CREATE" ||
								 Event == "GUILD_DELETE" || Event == "GUILD_MEMBER_ADD" || Event == "GUILD_MEMBER_UPDATE" || Event == "GUILD_MEMBER_REMOVE" ||
								 Event == "GUILD_ROLE_DELETE" || Event == "GUILD_MEMBERS_CHUNK")))
						OnStaffEvent(Event, pData);
					if(Event == "READY" || Event == "RESUMED")
					{
						if(Event == "READY")
						{
							Session = StringField(pData, "session_id");
							Host = ResumeHost(StringField(pData, "resume_gateway_url"));
						}
						Ready = true;
						Retry = 5s;
						log_info("discord", "Gateway %s (account DMs%s%s)", Event == "READY" ? "connected" : "resumed", GuildChat ? ", channel chat" : "", GuildStaff ? ", staff roles" : "");
					}
					else if(Event == "MESSAGE_CREATE" && (Ready || !Session.empty()))
						OnMessage(pData);
				}
			}
		}
		if(GuildStaff)
			OnStaffEvent("DISCONNECTED", nullptr);
		Ready = false;
		if(Stop)
			break;
		if(Reason.empty())
			Reason = Socket.Error();
		const auto Elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(TClock::now() - AttemptStarted).count();
		if(CloseCode != 0)
			log_warn("discord", "Gateway disconnected after %lld ms: %s (close code %d)", (long long)Elapsed, Reason.c_str(), CloseCode);
		else
			log_warn("discord", "Gateway disconnected after %lld ms: %s", (long long)Elapsed, Reason.c_str());
		if(CloseCode == 4014 && GuildStaff)
		{
			if(GuildChat)
			{
				log_warn("discord", "Discord denied a privileged intent. Retrying staff roles without channel chat.");
				GuildChat = false;
			}
			else
			{
				log_warn("discord", "Discord denied Server Members Intent. Enable the intent and restart for staff roles.");
				GuildStaff = false;
				GuildChat = ConfiguredGuildChat;
			}
			CloseCode = 4009;
		}
		else if(CloseCode == 4014 && GuildChat)
		{
			log_warn("discord", "Discord denied Message Content Intent. Account DMs will reconnect. Enable the intent and restart for channel chat.");
			GuildChat = false;
			CloseCode = 4009;
		}
		if(CloseCode == 4004 || (CloseCode >= 4010 && CloseCode <= 4014))
		{
			log_error("discord", "Check schnupp_discord_bot_token and the bot's Gateway intents");
			break;
		}
		if(ResetSession || CloseCode == 4007 || CloseCode == 4009 || CloseCode == 1000 || CloseCode == 1001)
		{
			Session.clear();
			Host = DEFAULT_HOST;
			Sequence = -1;
		}
		const auto RetryAt = TClock::now() + Retry;
		while(!Stop && TClock::now() < RetryAt)
			std::this_thread::sleep_for(100ms);
		Retry = std::min(Retry * 2, 120s);
	}
}
