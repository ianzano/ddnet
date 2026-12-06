#include "discord_chat_bridge.h"

#include "discord_gateway.h"

#include <base/log.h>
#include <base/str.h>
#include <base/time.h>

#include <engine/http.h>
#include <engine/server.h>
#include <engine/shared/config.h>
#include <engine/shared/json.h>
#include <engine/shared/jsonwriter.h>
#include <engine/shared/network.h>
#include <engine/shared/protocol.h>

#include <game/gamecore.h>

#include <curl/curl.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <memory>
#include <string_view>
#include <utility>

namespace
{
	using namespace std::chrono_literals;
	using TClock = std::chrono::steady_clock;
	using TJson = std::unique_ptr<json_value, decltype(&json_value_free)>;

	constexpr std::string_view WEBHOOK_PREFIX = "https://discord.com/api/webhooks/";
	constexpr size_t MAX_QUEUE_SIZE = 128;
	constexpr size_t MAX_RESPONSE_SIZE = 4 * 1024 * 1024;

	bool IsDiscordId(std::string_view Value)
	{
		uint64_t Id = 0;
		if(Value.empty())
			return false;
		const auto [pEnd, Error] = std::from_chars(Value.data(), Value.data() + Value.size(), Id);
		return Error == std::errc{} && pEnd == Value.data() + Value.size() && Id > 0;
	}

	bool IsToken(std::string_view Value, std::string_view ExtraCharacters)
	{
		return !Value.empty() && std::all_of(Value.begin(), Value.end(), [ExtraCharacters](char c) {
			return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || ExtraCharacters.find(c) != std::string_view::npos;
		});
	}

	const char *StringField(const json_value *pObject, const char *pKey)
	{
		const json_value *pValue = json_object_get(pObject, pKey);
		return pValue->type == json_string ? json_string_get(pValue) : "";
	}

	size_t WriteResponse(char *pData, size_t Size, size_t Count, void *pUser)
	{
		auto &Body = *static_cast<std::string *>(pUser);
		const size_t Bytes = Size * Count;
		if(Bytes > MAX_RESPONSE_SIZE - Body.size())
			return 0;
		Body.append(pData, Bytes);
		return Bytes;
	}

	struct CResponse
	{
		CURLcode m_Error = CURLE_OK;
		long m_Status = 0;
		std::string m_Body;

		bool Ok() const { return m_Error == CURLE_OK && m_Status >= 200 && m_Status < 300; }
		bool Rejected() const { return m_Status == 401 || m_Status == 403 || m_Status == 404; }
		TJson Json() const { return {JsonParse(m_Body.data(), m_Body.size()), json_value_free}; }
	};

	CResponse Request(CURL *pCurl, const std::string &Url, const char *pHeader, const std::string *pPayload = nullptr, const char *pMethod = nullptr, long TimeoutMs = 4000L)
	{
		CResponse Response;
		// Use a private handle so DDNet's HTTP debug logging cannot expose credentials.
		std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> pHeaders(pHeader ? curl_slist_append(nullptr, pHeader) : nullptr, curl_slist_free_all);
		if(pHeader && !pHeaders)
		{
			Response.m_Error = CURLE_OUT_OF_MEMORY;
			return Response;
		}
		if(pPayload)
		{
			curl_slist *pJsonHeaders = curl_slist_append(pHeaders.get(), "Content-Type: application/json");
			if(!pJsonHeaders)
			{
				Response.m_Error = CURLE_OUT_OF_MEMORY;
				return Response;
			}
			pHeaders.release();
			pHeaders.reset(pJsonHeaders);
		}

		curl_easy_setopt(pCurl, CURLOPT_URL, Url.c_str());
		curl_easy_setopt(pCurl, CURLOPT_HTTPHEADER, pHeaders.get());
		curl_easy_setopt(pCurl, CURLOPT_USERAGENT, "DiscordBot (https://ddnet.org, 1.0)");
		curl_easy_setopt(pCurl, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(pCurl, CURLOPT_CONNECTTIMEOUT_MS, std::min(2000L, TimeoutMs));
		curl_easy_setopt(pCurl, CURLOPT_TIMEOUT_MS, TimeoutMs);
		curl_easy_setopt(pCurl, CURLOPT_ACCEPT_ENCODING, "");
		curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION, WriteResponse);
		curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &Response.m_Body);
		if(pMethod)
			curl_easy_setopt(pCurl, CURLOPT_CUSTOMREQUEST, pMethod);
		if(pPayload)
		{
			curl_easy_setopt(pCurl, CURLOPT_POSTFIELDS, pPayload->c_str());
			curl_easy_setopt(pCurl, CURLOPT_POSTFIELDSIZE, static_cast<long>(pPayload->size()));
		}
		Response.m_Error = curl_easy_perform(pCurl);
		curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &Response.m_Status);
		curl_easy_reset(pCurl);
		return Response;
	}

	TClock::duration RetryDelay(const CResponse &Response, const char *pOperation)
	{
		if(Response.m_Status == 429)
		{
			const TJson pJson = Response.Json();
			if(pJson)
			{
				const json_value *pDelay = json_object_get(pJson.get(), "retry_after");
				const double Seconds = pDelay->type == json_double ? pDelay->u.dbl : (pDelay->type == json_integer ? pDelay->u.integer : 0);
				if(std::isfinite(Seconds) && Seconds > 0 && Seconds < 365 * 24 * 60 * 60)
					return std::chrono::ceil<std::chrono::milliseconds>(std::chrono::duration<double>(Seconds));
			}
		}
		log_warn("discord", "%s failed (HTTP %ld, curl %d)", pOperation, Response.m_Status, static_cast<int>(Response.m_Error));
		return 10s;
	}

	std::string MessagePayload(const char *pName, const char *pText, const std::string &AvatarUrl, bool Notice)
	{
		CJsonStringWriter Writer;
		Writer.BeginObject();
		if(*pName)
		{
			Writer.WriteAttribute("username");
			Writer.WriteStrValue(pName);
		}
		if(!AvatarUrl.empty())
		{
			Writer.WriteAttribute("avatar_url");
			Writer.WriteStrValue(AvatarUrl.c_str());
		}
		Writer.WriteAttribute("content");
		if(Notice)
		{
			std::string Italic("*");
			for(const char c : std::string_view(pText))
			{
				if(std::string_view("\\*_`~|").find(c) != std::string_view::npos)
					Italic += '\\';
				Italic += c == '\n' || c == '\r' ? ' ' : c;
			}
			Italic += '*';
			Writer.WriteStrValue(Italic.c_str());
		}
		else
			Writer.WriteStrValue(pText);
		Writer.WriteAttribute("allowed_mentions");
		Writer.BeginObject();
		Writer.WriteAttribute("parse");
		Writer.BeginArray();
		Writer.EndArray();
		Writer.EndObject();
		Writer.EndObject();
		return Writer.GetOutputString();
	}

	constexpr const char *DISCORD_API = "https://discord.com/api/v10";
	constexpr int EPHEMERAL_MESSAGE = 1 << 6;

	std::string InteractionPayload(const char *pText, bool Initial, bool Followup = false)
	{
		CJsonStringWriter Writer;
		Writer.BeginObject();
		if(Initial)
		{
			Writer.WriteAttribute("type");
			Writer.WriteIntValue(pText ? 4 : 5);
			Writer.WriteAttribute("data");
			Writer.BeginObject();
		}
		if(Initial || Followup)
		{
			Writer.WriteAttribute("flags");
			Writer.WriteIntValue(EPHEMERAL_MESSAGE);
		}
		if(pText)
		{
			Writer.WriteAttribute("content");
			Writer.WriteStrValue(pText);
			Writer.WriteAttribute("allowed_mentions");
			Writer.BeginObject();
			Writer.WriteAttribute("parse");
			Writer.BeginArray();
			Writer.EndArray();
			Writer.EndObject();
		}
		if(Initial)
			Writer.EndObject();
		Writer.EndObject();
		return Writer.GetOutputString();
	}

	CDiscordChatBridge::CIncomingMessage FormatIncoming(const json_value *pMessage, bool &WarnedMissingContent)
	{
		const json_value *pAuthor = json_object_get(pMessage, "author");
		const char *pId = StringField(pAuthor, "id");
		const json_value *pType = json_object_get(pMessage, "type");
		const json_value *pBot = json_object_get(pAuthor, "bot");
		const int Type = pType->type == json_integer ? json_int_get(pType) : -1;
		if((Type != 0 && Type != 19) || !IsDiscordId(pId) ||
			(pBot->type == json_boolean && json_boolean_get(pBot)) || *StringField(pMessage, "webhook_id"))
			return {};

		const char *pContent = StringField(pMessage, "content");
		if(!*pContent && !WarnedMissingContent &&
			json_array_length(json_object_get(pMessage, "attachments")) == 0 &&
			json_array_length(json_object_get(pMessage, "embeds")) == 0 &&
			json_array_length(json_object_get(pMessage, "sticker_items")) == 0 &&
			json_object_get(pMessage, "poll")->type != json_object)
		{
			log_warn("discord", "Discord returned a message with no readable text. Check that the bot has Message Content Intent enabled in the Discord Developer Portal");
			WarnedMissingContent = true;
		}
		if(!*str_utf8_skip_whitespaces(pContent))
			return {};

		char aLine[MAX_CHAT_LENGTH];
		str_copy(aLine, pContent);
		str_sanitize_cc(aLine);
		str_utf8_trim_right(aLine);
		return {"", aLine, pId, {}};
	}

	bool HasRole(const json_value *pMessage, const std::string &RoleId)
	{
		const auto *pRoles = json_object_get(json_object_get(pMessage, "member"), "roles");
		for(int i = 0; i < json_array_length(pRoles); ++i)
		{
			const auto *pRole = json_array_get(pRoles, i);
			if(pRole->type == json_string && RoleId == json_string_get(pRole))
				return true;
		}
		return false;
	}
} // namespace

CDiscordChatBridge::~CDiscordChatBridge()
{
	Shutdown();
}

template<std::string CDiscordChatBridge::*Setting>
void CDiscordChatBridge::ConSetStartupSetting(IConsole::IResult *pResult, void *pUserData)
{
	auto *pBridge = static_cast<CDiscordChatBridge *>(pUserData);
	if(pBridge->m_Started)
	{
		log_info("discord", "Change this setting in autoexec_server.cfg and restart the server");
		return;
	}
	pBridge->*Setting = pResult->GetString(0);
}

void CDiscordChatBridge::RegisterCommands(IConsole *pConsole)
{
	constexpr int Flags = CFGFLAG_SERVER | CFGFLAG_NONTEEHISTORIC;
	pConsole->Register("schnupp_discord_webhook_url", "s[url]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_WebhookUrl>, this, "Discord incoming webhook URL for outgoing chat (startup only)");
	pConsole->Register("schnupp_discord_server_name", "s[name]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_ServerNoticeName>, this, "Discord display name for server notices, or empty to use the webhook name (startup only)");
	pConsole->Register("schnupp_discord_avatar_base_url", "s[url]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_AvatarBaseUrl>, this, "Override the public HTTPS directory for skin avatars, or set empty to use the webhook avatar (startup only)");
	pConsole->Register("schnupp_discord_bot_token", "s[token]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_BotToken>, this, "Discord bot token for incoming chat and account DMs (startup only)");
	pConsole->Register("schnupp_discord_channel_id", "s[id]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_ChannelId>, this, "Override the Discord text channel for incoming chat (defaults to the webhook channel)");
	pConsole->Register("schnupp_discord_guild_id", "s[id]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_GuildId>, this, "Discord server ID for the bridge and staff roles (startup only)");
	pConsole->Register("schnupp_discord_bridge_role_id", "s[id]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_BridgeRoleId>, this, "Discord role granted after account verification and required for incoming Discord chat (startup only, empty or 0 disables the role)");
	pConsole->Register("schnupp_discord_staff_mod_role_id", "s[id]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_StaffModRoleId>, this, "Discord role ID for moderator RCON access (startup only, empty or 0 disables)");
	pConsole->Register("schnupp_discord_staff_admin_role_id", "s[id]", Flags, ConSetStartupSetting<&CDiscordChatBridge::m_StaffAdminRoleId>, this, "Discord role ID for administrator RCON access (startup only, empty or 0 disables)");
}

void CDiscordChatBridge::Start()
{
	m_Started = true;
	m_Staff.Configure(m_GuildId, m_StaffModRoleId, m_StaffAdminRoleId);
	if(!m_AvatarBaseUrl.empty())
	{
		constexpr std::string_view Scheme = "https://";
		if(!m_AvatarBaseUrl.starts_with(Scheme) || m_AvatarBaseUrl.size() == Scheme.size() ||
			m_AvatarBaseUrl[Scheme.size()] == '/' || m_AvatarBaseUrl.find_first_of("?#@\\ \t\r\n") != std::string::npos)
		{
			log_warn("discord", "schnupp_discord_avatar_base_url must be a public HTTPS directory URL");
			m_AvatarBaseUrl.clear();
		}
		else if(!m_AvatarBaseUrl.ends_with('/'))
			m_AvatarBaseUrl += '/';
	}

	if(!m_WebhookUrl.empty())
	{
		const std::string_view Url(m_WebhookUrl);
		const size_t Separator = Url.find('/', WEBHOOK_PREFIX.size());
		if(Url.starts_with(WEBHOOK_PREFIX) && Separator != std::string_view::npos &&
			IsDiscordId(Url.substr(WEBHOOK_PREFIX.size(), Separator - WEBHOOK_PREFIX.size())) &&
			IsToken(Url.substr(Separator + 1), "_-"))
		{
			m_SendEnabled = true;
		}
		else
			log_warn("discord", "schnupp_discord_webhook_url must be a Discord incoming webhook URL");
	}

	const bool BotConfigured = IsToken(m_BotToken, "._-");
	const bool RoleConfigured = !m_BridgeRoleId.empty() && m_BridgeRoleId != "0";
	if(RoleConfigured)
	{
		m_AssignRegistrationRole = BotConfigured && IsDiscordId(m_GuildId) && IsDiscordId(m_BridgeRoleId) &&
					   m_BridgeRoleId != m_GuildId && m_BridgeRoleId != m_StaffModRoleId && m_BridgeRoleId != m_StaffAdminRoleId;
		if(!m_AssignRegistrationRole)
			log_warn("discord", "The bridge role requires a bot token, a numeric schnupp_discord_guild_id and a dedicated role ID. Incoming Discord chat is disabled.");
	}
	if(!m_ChannelId.empty() && IsDiscordId(m_ChannelId))
		m_ResolvedChannel = m_ChannelId;
	else if(!m_ChannelId.empty())
		log_warn("discord", "schnupp_discord_channel_id must be a numeric Discord channel ID");
	m_ReceiveEnabled = BotConfigured && (!RoleConfigured || m_AssignRegistrationRole) &&
			   (!m_ResolvedChannel.empty() || (m_ChannelId.empty() && m_SendEnabled));
	if(!BotConfigured && (!m_BotToken.empty() || m_SendEnabled || m_Staff.Enabled()))
		log_warn("discord", "Set schnupp_discord_bot_token to receive Discord chat and account DMs");

	if(m_SendEnabled || m_ReceiveEnabled || m_AssignRegistrationRole)
		m_Worker = std::thread(&CDiscordChatBridge::Run, this);
	if(BotConfigured)
	{
		m_GatewayWorker = std::thread([this] {
			RunDiscordGateway(m_BotToken, m_ReceiveEnabled, m_Staff.Enabled(), m_Stop, m_GatewayReady,
				[this](const json_value *pMessage) { OnGatewayMessage(pMessage); },
				[this](std::string_view Event, const json_value *pData) { OnGatewayEvent(Event, pData); },
				[this] { return m_Staff.TakeGatewayRequest(); });
		});
	}
}

void CDiscordChatBridge::Shutdown()
{
	{
		std::lock_guard Lock(m_Mutex);
		m_Stop = true;
	}
	m_Wakeup.notify_one();
	if(m_Worker.joinable())
		m_Worker.join();
	if(m_GatewayWorker.joinable())
		m_GatewayWorker.join();
}

void CDiscordChatBridge::Send(const char *pName, const char *pText, const char *pSkin)
{
	QueueMessage(pName, pText, pSkin);
}

void CDiscordChatBridge::SendNotice(const char *pText)
{
	QueueMessage(m_ServerNoticeName.c_str(), pText, nullptr);
}

void CDiscordChatBridge::QueueCommandReply(const CIncomingMessage &Message, const char *pText)
{
	std::lock_guard Lock(m_Mutex);
	if(m_CommandReplies.size() < MAX_QUEUE_SIZE)
	{
		m_CommandReplies.push_back({Message.m_InteractionToken, pText});
		m_Wakeup.notify_one();
	}
}

bool CDiscordChatBridge::CanExecuteRcon(const CIncomingMessage &Message)
{
	std::lock_guard Lock(m_Mutex);
	return m_GatewayReady && Message.m_RconAuthEpoch == m_RconAuthEpoch &&
	       TClock::now() - Message.m_RconReceived < 10s;
}

void CDiscordChatBridge::QueueRegistrationRole(const std::string &DiscordId)
{
	if(!m_AssignRegistrationRole || !IsDiscordId(DiscordId))
		return;

	std::lock_guard Lock(m_Mutex);
	if(std::find(m_RegistrationRoles.begin(), m_RegistrationRoles.end(), DiscordId) != m_RegistrationRoles.end())
		return;
	if(m_RegistrationRoles.size() >= MAX_QUEUE_SIZE)
	{
		log_warn("discord", "Bridge role queue is full. A new Discord-verified login can retry the assignment.");
		return;
	}
	m_RegistrationRoles.push_back(DiscordId);
	m_Wakeup.notify_one();
}

void CDiscordChatBridge::QueueMessage(const char *pName, const char *pText, const char *pSkin)
{
	std::lock_guard Lock(m_Mutex);
	if(!m_SendEnabled || m_Outbound.size() >= MAX_QUEUE_SIZE || !*pText || !str_utf8_check(pName) || !str_utf8_check(pText))
		return;

	std::string AvatarUrl;
	if(pSkin && !m_AvatarBaseUrl.empty() && str_valid_filename(pSkin) && str_utf8_check(pSkin))
	{
		char aEscaped[3 * MAX_SKIN_LENGTH + 1];
		EscapeUrl(aEscaped, pSkin);
		AvatarUrl = m_AvatarBaseUrl + aEscaped + ".png";
	}
	const bool Notice = pSkin == nullptr;
	m_Outbound.push_back({
		MessagePayload(pName, pText, AvatarUrl, Notice),
		Notice && *pName ? MessagePayload("", pText, AvatarUrl, true) : std::string{},
	});
	m_Wakeup.notify_one();
}

bool CDiscordChatBridge::TakeIncoming(CIncomingMessage &Message)
{
	std::lock_guard Lock(m_Mutex);
	if(m_Inbound.empty())
		return false;
	Message = std::move(m_Inbound.front());
	m_Inbound.pop_front();
	return true;
}

bool CDiscordChatBridge::TakeAccountCode(CAccountCode &Code)
{
	std::lock_guard Lock(m_Mutex);
	if(m_AccountCodes.empty())
		return false;
	Code = std::move(m_AccountCodes.front());
	m_AccountCodes.pop_front();
	return true;
}

void CDiscordChatBridge::OnGatewayEvent(std::string_view Event, const json_value *pData)
{
	m_Staff.OnGatewayEvent(Event, pData);
	if(!m_ReceiveEnabled || !m_Staff.Enabled())
		return;

	if(Event == "INTERACTION_CREATE")
	{
		OnRconInteraction(pData);
		return;
	}

	if(Event == "READY")
	{
		const char *pId = StringField(json_object_get(pData, "application"), "id");
		if(IsDiscordId(pId))
		{
			std::lock_guard Lock(m_Mutex);
			m_ApplicationId = pId;
			m_Wakeup.notify_one();
		}
	}
	else if(Event == "DISCONNECTED" ||
		(Event == "GUILD_DELETE" && m_GuildId == StringField(pData, "id")) ||
		((Event == "GUILD_MEMBER_REMOVE" || Event == "GUILD_MEMBER_UPDATE" || Event == "GUILD_ROLE_DELETE") &&
			m_GuildId == StringField(pData, "guild_id")))
	{
		std::lock_guard Lock(m_Mutex);
		++m_RconAuthEpoch;
	}
}

void CDiscordChatBridge::OnRconInteraction(const json_value *pData)
{
	const auto *pInteractionType = json_object_get(pData, "type");
	const auto *pCommand = json_object_get(pData, "data");
	if(pInteractionType->type != json_integer || json_int_get(pInteractionType) != 2 ||
		str_comp(StringField(pCommand, "name"), "rcon") != 0)
		return;

	const std::string Id = StringField(pData, "id");
	const std::string Token = StringField(pData, "token");
	if(!IsDiscordId(Id) || !IsToken(Token, "._-"))
		return;

	const auto *pMember = json_object_get(pData, "member");
	const auto *pUser = json_object_get(pMember, "user");
	const char *pUserId = StringField(pUser, "id");
	const auto *pBot = json_object_get(pUser, "bot");
	const auto *pOption = json_array_get(json_object_get(pCommand, "options"), 0);
	std::string Command = StringField(pOption, "value");
	str_sanitize_cc(Command.data());
	str_utf8_trim_right(Command.data());
	Command.resize(str_length(Command.c_str()));

	CIncomingMessage Message;
	Message.m_RconReceived = TClock::now();
	Message.m_RconAuthLevel = m_Staff.RconAuthLevel(pData);
	const char *pError = nullptr;
	{
		std::lock_guard Lock(m_Mutex);
		if(m_ApplicationId.empty() || m_ApplicationId != StringField(pData, "application_id"))
			return;

		const char *pChannel = StringField(json_object_get(pData, "channel"), "id");
		if(!*pChannel)
			pChannel = StringField(pData, "channel_id");
		// Several DDNet servers can share one bot and use different bridge channels.
		if(m_ResolvedChannel.empty() || m_ResolvedChannel != pChannel || m_GuildId != StringField(pData, "guild_id"))
			return;
		if(Message.m_RconAuthLevel == AUTHED_NO || !IsDiscordId(pUserId) ||
			(pBot->type == json_boolean && json_boolean_get(pBot)) ||
			(m_AssignRegistrationRole && !HasRole(pData, m_BridgeRoleId)))
			pError = "You do not have the Discord roles required for DDNet RCON.";
		else if(str_comp(StringField(pOption, "name"), "command") != 0 ||
			!*str_utf8_skip_whitespaces(Command.c_str()) || Command.size() >= NET_MAX_PACKETSIZE || !str_utf8_check(Command.c_str()))
			pError = "Enter a DDNet RCON command shorter than 1400 bytes.";
		else if(!m_GatewayReady || m_Stop || m_Inbound.size() >= MAX_QUEUE_SIZE)
			pError = "The DDNet bridge is busy or unavailable. Try again shortly.";
		else
			Message.m_RconAuthEpoch = m_RconAuthEpoch;
	}

	// Discord requires the initial acknowledgment within three seconds.
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> pCurl(curl_easy_init(), curl_easy_cleanup);
	if(!pCurl)
		return;
	const std::string Url = std::string(DISCORD_API) + "/interactions/" + Id + "/" + Token + "/callback";
	const std::string Payload = InteractionPayload(pError, true);
	const CResponse Response = Request(pCurl.get(), Url, nullptr, &Payload, nullptr, 2200L);
	if(!Response.Ok())
	{
		log_warn("discord", "Acknowledging /rcon failed (HTTP %ld, curl %d)", Response.m_Status, static_cast<int>(Response.m_Error));
		return;
	}
	if(pError)
		return;

	Message.m_Text = std::move(Command);
	Message.m_DiscordId = pUserId;
	Message.m_InteractionToken = Token;
	std::lock_guard Lock(m_Mutex);
	m_Inbound.push_back(std::move(Message));
}

void CDiscordChatBridge::OnGatewayMessage(const json_value *pMessage)
{
	const std::string_view GuildId = StringField(pMessage, "guild_id");
	if(!GuildId.empty())
	{
		std::lock_guard Lock(m_Mutex);
		if(!m_ReceiveEnabled || m_ResolvedChannel.empty() || m_ResolvedChannel != StringField(pMessage, "channel_id") ||
			m_Inbound.size() >= MAX_QUEUE_SIZE)
			return;
		if(m_AssignRegistrationRole && (GuildId != m_GuildId || !HasRole(pMessage, m_BridgeRoleId)))
			return;
		auto Message = FormatIncoming(pMessage, m_WarnedMissingContent);
		if(!Message.m_Text.empty())
			m_Inbound.push_back(std::move(Message));
		return;
	}

	const auto *pAuthor = json_object_get(pMessage, "author");
	const char *pId = StringField(pAuthor, "id");
	const std::string_view Name = StringField(pAuthor, "username");
	const auto *pType = json_object_get(pMessage, "type");
	const auto *pBot = json_object_get(pAuthor, "bot");
	if(pType->type != json_integer || (json_int_get(pType) != 0 && json_int_get(pType) != 19) ||
		(pBot->type == json_boolean && json_boolean_get(pBot)) || *StringField(pMessage, "webhook_id") || !IsDiscordId(pId) ||
		Name.size() < 2 || Name.size() > 32 || !std::all_of(Name.begin(), Name.end(), [](char Ch) {
			return (Ch >= 'a' && Ch <= 'z') || (Ch >= '0' && Ch <= '9') || Ch == '_' || Ch == '.';
		}))
		return;
	std::string_view Code = StringField(pMessage, "content");
	const auto Begin = Code.find_first_not_of(" \t\r\n");
	if(Begin == Code.npos)
		return;
	Code = Code.substr(Begin, Code.find_last_not_of(" \t\r\n") - Begin + 1);
	if(Code.size() != 4 || !std::all_of(Code.begin(), Code.end(), [](char Ch) { return Ch >= '0' && Ch <= '9'; }))
		return;

	const auto Now = TClock::now();
	if(Now >= m_CodeRateReset)
	{
		m_CodeRateReset = Now + 60s;
		m_CodeAttempts.clear();
	}
	if(m_CodeAttempts.size() >= 256 && !m_CodeAttempts.contains(pId))
		return;
	int &Attempts = m_CodeAttempts[pId];
	if(Attempts >= 4)
		return;
	++Attempts;

	std::lock_guard Lock(m_Mutex);
	if(m_AccountCodes.size() < MAX_QUEUE_SIZE)
		m_AccountCodes.push_back({std::string(Code), pId, std::string(Name), time_get_impl()});
}

void CDiscordChatBridge::ResetChatSlots()
{
	m_aChatSlots.fill({});
}

void CDiscordChatBridge::ResetChatSlot(int ClientId)
{
	m_aChatSlots[ClientId] = {};
}

void CDiscordChatBridge::QueueIncomingChat(int ClientId, const CIncomingMessage &Message)
{
	auto &Queue = m_aChatSlots[ClientId].m_Queue;
	if(Queue.size() < MAX_QUEUE_SIZE)
		Queue.push_back(Message);
}

void CDiscordChatBridge::SnapChatSlot(IServer &Server, int ClientId)
{
	auto &Slot = m_aChatSlots[ClientId];
	if(Slot.m_Id < 0 || Server.IsSixup(ClientId) ||
		(Server.ClientSupportsServerMaxClients(ClientId) && !Server.ClientSlotEmpty(Slot.m_Id)))
		return;

	CNetObj_ClientInfo Info = {};
	StrToInts(Info.m_aName, std::size(Info.m_aName), Slot.m_Name.c_str());
	StrToInts(Info.m_aSkin, std::size(Info.m_aSkin), "default");
	Info.m_Country = -1;
	if(Server.SnapNewItem(Slot.m_Id, Info) && Slot.m_FirstSnapshot < 0)
		Slot.m_FirstSnapshot = Server.Tick();
}

void CDiscordChatBridge::TickChatSlot(IServer &Server, int ClientId, bool Muted)
{
	auto &Slot = m_aChatSlots[ClientId];
	if(Muted)
		Slot.m_Queue.clear();
	IServer::CClientInfo ClientInfo;
	if(Slot.m_Queue.empty() || !Server.GetClientInfo(ClientId, &ClientInfo))
		return;

	// A retransmitted chat packet must still resolve to the original sender name.
	if(Slot.m_ChatSequence >= 0 && !CNetBase::IsSeqInBackroom(Slot.m_ChatSequence, ClientInfo.m_PeerAck))
		return;
	Slot.m_ChatSequence = -1;

	const auto &Message = Slot.m_Queue.front();
	const bool Sixup = Server.IsSixup(ClientId);
	int Id = Server.GetMaxClients(ClientId) - 3;
	if(Server.ClientSupportsServerMaxClients(ClientId))
	{
		Id = Slot.m_Id >= 0 ? Slot.m_Id : Server.GetMaxClients(ClientId) - 1;
		if(!Server.ClientSlotEmpty(Id))
		{
			Id = Server.GetMaxClients(ClientId) - 1;
			while(Id >= 0 && !Server.ClientSlotEmpty(Id))
				--Id;
		}
	}

	constexpr int Flags = MSGFLAG_VITAL | MSGFLAG_NORECORD;
	if(Id < 0)
	{
		const std::string Text = Message.m_Name + ": " + Message.m_Text;
		const CNetMsg_Sv_Chat Msg = {0, -1, Text.c_str()};
		Server.SendPackMsgOne(&Msg, Flags, ClientId);
		Slot.m_Queue.pop_front();
		return;
	}

	if(Slot.m_Id != Id || Slot.m_Name != Message.m_Name)
	{
		if(Sixup)
		{
			if(Slot.m_Id >= 0)
			{
				const protocol7::CNetMsg_Sv_ClientDrop Drop = {Slot.m_Id, "", 1};
				Server.SendPackMsgOne(&Drop, Flags, ClientId);
			}
			protocol7::CNetMsg_Sv_ClientInfo Info = {};
			Info.m_ClientId = Id;
			Info.m_Team = TEAM_BLUE;
			Info.m_pName = Message.m_Name.c_str();
			Info.m_pClan = "";
			Info.m_Country = -1;
			Info.m_Silent = 1;
			for(auto &pPart : Info.m_apSkinPartNames)
				pPart = "standard";
			Server.SendPackMsgOne(&Info, Flags, ClientId);
			Server.GetClientInfo(ClientId, &ClientInfo);
			Slot.m_InfoSequence = ClientInfo.m_SendSequence;
		}
		Slot.m_Id = Id;
		Slot.m_Name = Message.m_Name;
		Slot.m_FirstSnapshot = -1;
	}

	if(Sixup && Slot.m_InfoSequence >= 0)
	{
		if(!CNetBase::IsSeqInBackroom(Slot.m_InfoSequence, ClientInfo.m_PeerAck))
			return;
		// DDNet's 0.7 translator copies client info into the next snapshot.
		Slot.m_FirstSnapshot = Server.Tick() + 1;
		Slot.m_InfoSequence = -1;
	}
	if(Slot.m_FirstSnapshot < 0 || ClientInfo.m_LastAckedSnapshot < Slot.m_FirstSnapshot)
		return;

	if(Sixup)
	{
		const protocol7::CNetMsg_Sv_Chat Msg = {protocol7::CHAT_ALL, Id, -1, Message.m_Text.c_str()};
		Server.SendPackMsgOne(&Msg, Flags, ClientId);
	}
	else
	{
		const CNetMsg_Sv_Chat Msg = {0, Id, Message.m_Text.c_str()};
		Server.SendPackMsgOne(&Msg, Flags, ClientId);
	}
	Server.GetClientInfo(ClientId, &ClientInfo);
	Slot.m_ChatSequence = ClientInfo.m_SendSequence;
	Slot.m_Queue.pop_front();
}

void CDiscordChatBridge::Run()
{
	std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> pCurl(curl_easy_init(), curl_easy_cleanup);
	if(!pCurl)
	{
		log_error("discord", "Failed to initialize the Discord HTTP client");
		return;
	}

	const std::string ExecuteWebhookUrl = m_WebhookUrl + "?wait=true";
	const std::string BotAuthorization = "Authorization: Bot " + m_BotToken;
	const std::string GuildMembersUrl = "https://discord.com/api/v10/guilds/" + m_GuildId + "/members/";
	auto SendAt = TClock::now();
	auto ReplyAt = TClock::now();
	auto RegisterCommandAt = TClock::now();
	auto AssignRoleAt = TClock::now();
	auto ResolveAt = m_ReceiveEnabled && m_ChannelId.empty() ? TClock::now() : TClock::time_point::max();
	CWebhookPost Pending;
	bool UseWebhookNoticeName = false;
	std::string RegisteredApplication;
	auto ShutdownDeadline = TClock::time_point::max();
	while(true)
	{
		std::string RoleRecipient;
		CCommandReply CommandReply;
		std::string ApplicationId;
		bool RegisterCommand = false;
		{
			std::unique_lock Lock(m_Mutex);
			if(m_Stop)
			{
				const auto Now = TClock::now();
				if(ShutdownDeadline == TClock::time_point::max())
					ShutdownDeadline = Now + 2s;
				if(m_CommandReplies.empty() || Now >= ShutdownDeadline)
					break;
			}
			if(Pending.m_Payload.empty() && !m_Outbound.empty())
			{
				Pending = std::move(m_Outbound.front());
				m_Outbound.pop_front();
			}
			auto Due = Pending.m_Payload.empty() ? ResolveAt : std::min(ResolveAt, SendAt);
			const auto Now = TClock::now();
			ApplicationId = m_ApplicationId;
			if(!m_Stop && !ApplicationId.empty() && ApplicationId != RegisteredApplication)
			{
				Due = std::min(Due, RegisterCommandAt);
				RegisterCommand = RegisterCommandAt <= Now;
			}
			if(!m_CommandReplies.empty())
			{
				Due = std::min(Due, ReplyAt);
				if(m_Stop || ReplyAt <= Now)
					CommandReply = m_CommandReplies.front();
			}
			if(!m_RegistrationRoles.empty())
			{
				Due = std::min(Due, AssignRoleAt);
				if(AssignRoleAt <= Now)
					RoleRecipient = m_RegistrationRoles.front();
			}
			if(!m_Stop && Now < Due)
			{
				if(Due == TClock::time_point::max())
					m_Wakeup.wait(Lock);
				else
					m_Wakeup.wait_until(Lock, Due);
				continue;
			}
		}

		if(!CommandReply.m_Token.empty())
		{
			// Leave room for code fences and cut only at a UTF-8 character boundary.
			std::string Chunk = CommandReply.m_Text.substr(CommandReply.m_Offset, 1800);
			Chunk.resize(str_utf8_fix_truncation(Chunk.data()));
			const size_t NextOffset = CommandReply.m_Offset + Chunk.size();
			const bool Followup = CommandReply.m_Offset != 0;
			if(Chunk.find("```") == std::string::npos)
				Chunk = "```\n" + Chunk + "\n```";
			const std::string Url = std::string(DISCORD_API) + "/webhooks/" + ApplicationId + "/" + CommandReply.m_Token +
						(Followup ? "" : "/messages/@original");
			const std::string Payload = InteractionPayload(Chunk.c_str(), false, Followup);
			const CResponse Response = Request(pCurl.get(), Url, nullptr, &Payload, Followup ? nullptr : "PATCH", m_Stop ? 1000L : 4000L);
			if(!Response.Ok())
				ReplyAt = TClock::now() + RetryDelay(Response, "Replying to /rcon");
			std::lock_guard Lock(m_Mutex);
			if(Response.Ok() && NextOffset < CommandReply.m_Text.size())
				m_CommandReplies.front().m_Offset = NextOffset;
			else if(Response.m_Status != 429 || m_Stop)
				m_CommandReplies.pop_front();
		}

		if(!m_Stop && RegisterCommand)
		{
			const std::string Url = std::string(DISCORD_API) + "/applications/" + ApplicationId + "/guilds/" + m_GuildId + "/commands";
			const std::string Payload = R"({"type":1,"name":"rcon","description":"Run a DDNet server console command","options":[{"type":3,"name":"command","description":"DDNet RCON command and arguments","required":true,"max_length":1399}]})";
			const CResponse Response = Request(pCurl.get(), Url, BotAuthorization.c_str(), &Payload);
			if(Response.Ok())
			{
				RegisteredApplication = ApplicationId;
				log_info("discord", "Registered /rcon in Discord guild %s", m_GuildId.c_str());
			}
			else
			{
				const auto Delay = RetryDelay(Response, "Registering /rcon");
				RegisterCommandAt = TClock::now() + (Response.Rejected() ? 60s : Delay);
			}
		}

		if(!m_Stop && TClock::now() >= ResolveAt)
		{
			const CResponse Response = Request(pCurl.get(), m_WebhookUrl, nullptr);
			const TJson pInfo = Response.Json();
			const char *pId = pInfo ? StringField(pInfo.get(), "channel_id") : "";
			if(Response.Ok() && IsDiscordId(pId))
			{
				std::lock_guard Lock(m_Mutex);
				m_ResolvedChannel = pId;
				log_info("discord", "Relaying Discord Gateway events for channel %s", pId);
				ResolveAt = TClock::time_point::max();
			}
			else
			{
				const auto Delay = RetryDelay(Response, "Resolving the Discord webhook channel");
				ResolveAt = TClock::now() + (Response.Rejected() ? 60s : Delay);
			}
		}

		if(!m_Stop && !Pending.m_Payload.empty() && TClock::now() >= SendAt)
		{
			const bool HasDefaultName = !Pending.m_DefaultNamePayload.empty();
			const bool TryNoticeOverride = HasDefaultName && !UseWebhookNoticeName;
			const std::string &Payload = HasDefaultName && !TryNoticeOverride ? Pending.m_DefaultNamePayload : Pending.m_Payload;
			CResponse Response = Request(pCurl.get(), ExecuteWebhookUrl, nullptr, &Payload);
			if(!m_Stop && TryNoticeOverride && Response.m_Status == 400)
			{
				Response = Request(pCurl.get(), ExecuteWebhookUrl, nullptr, &Pending.m_DefaultNamePayload);
				if(Response.Ok())
				{
					log_info("discord", "Using the webhook name for server notices after Discord rejected the name override");
					UseWebhookNoticeName = true;
				}
				else if(Response.m_Status == 429)
				{
					// Keep the fallback payload for this notice's rate-limit retry.
					Pending.m_Payload = std::move(Pending.m_DefaultNamePayload);
					Pending.m_DefaultNamePayload.clear();
				}
			}
			if(!Response.Ok())
				SendAt = TClock::now() + RetryDelay(Response, "Posting to the Discord webhook");
			if(Response.m_Status != 429)
				Pending = {};
			if(Response.Rejected())
			{
				std::lock_guard Lock(m_Mutex);
				m_SendEnabled = false;
				m_Outbound.clear();
			}
		}

		if(!m_Stop && !RoleRecipient.empty())
		{
			const std::string Url = GuildMembersUrl + RoleRecipient + "/roles/" + m_BridgeRoleId;
			const CResponse Response = Request(pCurl.get(), Url, BotAuthorization.c_str(), nullptr, "PUT");
			const bool Retry = Response.m_Error != CURLE_OK || Response.m_Status == 429 || Response.m_Status >= 500;
			if(Retry)
				AssignRoleAt = TClock::now() + RetryDelay(Response, "Assigning the Discord bridge role");
			else
			{
				if(!Response.Ok())
					log_warn("discord", "Could not assign the bridge role (HTTP %ld). Check the bot's permissions, role hierarchy and Discord server membership.", Response.m_Status);
				std::lock_guard Lock(m_Mutex);
				m_RegistrationRoles.pop_front();
			}
		}
	}
}
