// Copyright 2026 Reality Software Entertainment. MIT licensed.
//
// The playtest pause hook, engine free (std C++17 only): the control string,
// the mutual handshake, the time core and the line protocol. Ported from the
// Unreal plugin's Private/RavensightPlaytestCore.h (same rules, same names);
// the differences are the namespace, the SDK's own HMAC-SHA256 and random
// source, and a hello that states its capabilities. playtest_control.cpp only
// moves bytes over a loopback socket. Internal: not part of the public API.
// Contract: docs/playtest/PAUSE_HOOK_CONTRACT.md in the platform repository.
#pragma once

#include "delivery.hpp"
#include "ravensight/playtest_control.hpp"
#include "storage.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ravensight {
namespace playtest {

constexpr int Protocol = 1;
constexpr std::size_t MaxLineBytes = 65536;
constexpr int ConnectAttempts = 40;
constexpr int ConnectIntervalMs = 250;

// --- A small strict JSON value -------------------------------------------------

struct Json {
	enum class Kind { Null, Bool, Number, String, Array, Object } K = Kind::Null;
	bool B = false;
	double N = 0;
	std::string S;
	std::vector<Json> A;
	std::map<std::string, Json> O;

	static Json Num(double V) { Json J; J.K = Kind::Number; J.N = V; return J; }
	static Json Str(std::string V) { Json J; J.K = Kind::String; J.S = std::move(V); return J; }
	static Json Boolean(bool V) { Json J; J.K = Kind::Bool; J.B = V; return J; }
	static Json Obj() { Json J; J.K = Kind::Object; return J; }
	static Json Arr() { Json J; J.K = Kind::Array; return J; }
	bool IsObj() const { return K == Kind::Object; }
	bool Has(const std::string& Key) const { return K == Kind::Object && O.count(Key) > 0; }
	const Json* Get(const std::string& Key) const
	{
		if (K != Kind::Object) return nullptr;
		auto It = O.find(Key);
		return It == O.end() ? nullptr : &It->second;
	}
	Json& operator[](const std::string& Key) { K = Kind::Object; return O[Key]; }
};

namespace Detail {
struct Parser {
	const std::string& T;
	std::size_t I = 0;
	int Depth = 0;
	bool Ok = true;
	explicit Parser(const std::string& Text) : T(Text) {}
	void Ws() { while (I < T.size() && (T[I] == ' ' || T[I] == '\t' || T[I] == '\r' || T[I] == '\n')) ++I; }
	bool Lit(const char* L)
	{
		std::size_t N = std::char_traits<char>::length(L);
		if (T.compare(I, N, L) != 0) return false;
		I += N;
		return true;
	}
	static void Utf8(std::string& Out, unsigned Cp)
	{
		if (Cp < 0x80) Out += char(Cp);
		else if (Cp < 0x800) { Out += char(0xC0 | (Cp >> 6)); Out += char(0x80 | (Cp & 0x3F)); }
		else if (Cp < 0x10000) { Out += char(0xE0 | (Cp >> 12)); Out += char(0x80 | ((Cp >> 6) & 0x3F)); Out += char(0x80 | (Cp & 0x3F)); }
		else { Out += char(0xF0 | (Cp >> 18)); Out += char(0x80 | ((Cp >> 12) & 0x3F)); Out += char(0x80 | ((Cp >> 6) & 0x3F)); Out += char(0x80 | (Cp & 0x3F)); }
	}
	bool Hex4(unsigned& Out)
	{
		if (I + 4 > T.size()) return false;
		Out = 0;
		for (int K = 0; K < 4; ++K)
		{
			char C = T[I++];
			Out <<= 4;
			if (C >= '0' && C <= '9') Out |= unsigned(C - '0');
			else if (C >= 'a' && C <= 'f') Out |= unsigned(C - 'a' + 10);
			else if (C >= 'A' && C <= 'F') Out |= unsigned(C - 'A' + 10);
			else return false;
		}
		return true;
	}
	bool Str(std::string& Out)
	{
		if (I >= T.size() || T[I] != '"') return false;
		++I;
		while (I < T.size())
		{
			unsigned char C = static_cast<unsigned char>(T[I++]);
			if (C == '"') return true;
			if (C < 0x20) return false;
			if (C != '\\') { Out += char(C); continue; }
			if (I >= T.size()) return false;
			char E = T[I++];
			switch (E)
			{
			case '"': Out += '"'; break;
			case '\\': Out += '\\'; break;
			case '/': Out += '/'; break;
			case 'b': Out += '\b'; break;
			case 'f': Out += '\f'; break;
			case 'n': Out += '\n'; break;
			case 'r': Out += '\r'; break;
			case 't': Out += '\t'; break;
			case 'u':
			{
				unsigned Cp = 0;
				if (!Hex4(Cp)) return false;
				if (Cp >= 0xD800 && Cp <= 0xDBFF)
				{
					unsigned Lo = 0;
					if (!Lit("\\u") || !Hex4(Lo) || Lo < 0xDC00 || Lo > 0xDFFF) return false;
					Cp = 0x10000 + ((Cp - 0xD800) << 10) + (Lo - 0xDC00);
				}
				else if (Cp >= 0xDC00 && Cp <= 0xDFFF) return false;
				Utf8(Out, Cp);
				break;
			}
			default: return false;
			}
		}
		return false;
	}
	bool Value(Json& Out)
	{
		if (++Depth > 32) return false;
		Ws();
		if (I >= T.size()) return false;
		char C = T[I];
		bool R = true;
		if (C == '{')
		{
			Out = Json::Obj();
			++I; Ws();
			if (I < T.size() && T[I] == '}') { ++I; }
			else for (;;)
			{
				Ws();
				std::string Key;
				if (!Str(Key)) { R = false; break; }
				Ws();
				if (I >= T.size() || T[I] != ':') { R = false; break; }
				++I;
				Json V;
				if (!Value(V)) { R = false; break; }
				Out.O[Key] = std::move(V);
				Ws();
				if (I < T.size() && T[I] == ',') { ++I; continue; }
				if (I < T.size() && T[I] == '}') { ++I; break; }
				R = false; break;
			}
		}
		else if (C == '[')
		{
			Out = Json::Arr();
			++I; Ws();
			if (I < T.size() && T[I] == ']') { ++I; }
			else for (;;)
			{
				Json V;
				if (!Value(V)) { R = false; break; }
				Out.A.push_back(std::move(V));
				Ws();
				if (I < T.size() && T[I] == ',') { ++I; continue; }
				if (I < T.size() && T[I] == ']') { ++I; break; }
				R = false; break;
			}
		}
		else if (C == '"') { Out = Json::Str(""); R = Str(Out.S); }
		else if (Lit("true")) Out = Json::Boolean(true);
		else if (Lit("false")) Out = Json::Boolean(false);
		else if (Lit("null")) Out = Json();
		else
		{
			std::size_t Start = I;
			if (I < T.size() && T[I] == '-') ++I;
			while (I < T.size() && ((T[I] >= '0' && T[I] <= '9') || T[I] == '.' || T[I] == 'e' || T[I] == 'E' || T[I] == '+' || T[I] == '-')) ++I;
			if (I == Start) return false;
			char* End = nullptr;
			std::string Part = T.substr(Start, I - Start);
			double V = std::strtod(Part.c_str(), &End);
			if (End != Part.c_str() + Part.size() || !std::isfinite(V)) return false;
			Out = Json::Num(V);
		}
		--Depth;
		return R;
	}
};

inline bool ValidUtf8(const std::string& S)
{
	std::size_t I = 0;
	const std::size_t Size = S.size();
	while (I < Size)
	{
		unsigned char C = static_cast<unsigned char>(S[I]);
		std::size_t N;
		if (C < 0x80) N = 0;
		else if ((C >> 5) == 0x6) N = 1;
		else if ((C >> 4) == 0xE) N = 2;
		else if ((C >> 3) == 0x1E) N = 3;
		else return false;
		if (I + N >= Size && N > 0) return false;
		for (std::size_t K = 1; K <= N; ++K)
		{
			if ((static_cast<unsigned char>(S[I + K]) >> 6) != 0x2) return false;
		}
		I += N + 1;
	}
	return true;
}

inline void Escape(std::string& Out, const std::string& S)
{
	Out += '"';
	for (unsigned char C : S)
	{
		if (C == '"') Out += "\\\"";
		else if (C == '\\') Out += "\\\\";
		else if (C < 0x20) { char B[8]; std::snprintf(B, sizeof B, "\\u%04x", C); Out += B; }
		else Out += char(C);
	}
	Out += '"';
}
} // namespace Detail

/** Parses one JSON text; nullopt for anything malformed or not UTF-8. */
inline std::optional<Json> ParseJson(const std::string& Text)
{
	if (!Detail::ValidUtf8(Text)) return std::nullopt;
	Detail::Parser P(Text);
	Json Out;
	if (!P.Value(Out)) return std::nullopt;
	P.Ws();
	if (P.I != Text.size()) return std::nullopt;
	return Out;
}

inline std::string WriteJson(const Json& J)
{
	std::string Out;
	switch (J.K)
	{
	case Json::Kind::Null: Out = "null"; break;
	case Json::Kind::Bool: Out = J.B ? "true" : "false"; break;
	case Json::Kind::Number:
	{
		char B[40];
		if (!std::isfinite(J.N)) std::snprintf(B, sizeof B, "null");  // JSON has no NaN or infinity
		else if (std::floor(J.N) == J.N && std::fabs(J.N) < 9e15) std::snprintf(B, sizeof B, "%lld", static_cast<long long>(J.N));
		else
		{
			// The shortest form that reads back as the same number (1.7, not 1.6999999999999999).
			for (int Digits = 15; Digits <= 17; ++Digits)
			{
				std::snprintf(B, sizeof B, "%.*g", Digits, J.N);
				if (std::strtod(B, nullptr) == J.N) break;
			}
		}
		Out = B;
		break;
	}
	case Json::Kind::String: Detail::Escape(Out, J.S); break;
	case Json::Kind::Array:
		Out = "[";
		for (std::size_t I = 0; I < J.A.size(); ++I) { if (I) Out += ','; Out += WriteJson(J.A[I]); }
		Out += ']';
		break;
	case Json::Kind::Object:
	{
		Out = "{";
		bool First = true;
		for (const auto& Kv : J.O)
		{
			if (!First) Out += ',';
			First = false;
			Detail::Escape(Out, Kv.first);
			Out += ':';
			Out += WriteJson(Kv.second);
		}
		Out += '}';
		break;
	}
	}
	return Out;
}

/** An integral JSON number, else nullopt. */
inline std::optional<long long> IntOf(const Json* J)
{
	if (!J || J->K != Json::Kind::Number || std::floor(J->N) != J->N || std::fabs(J->N) > 9e15) return std::nullopt;
	return static_cast<long long>(J->N);
}

// --- Control string, activation, handshake --------------------------------------

inline bool IsHex64(const Json* J)
{
	if (!J || J->K != Json::Kind::String || J->S.size() != 64) return false;
	for (char C : J->S) if (!((C >= '0' && C <= '9') || (C >= 'a' && C <= 'f'))) return false;
	return true;
}

inline bool IsHex64(const std::string& S) { Json J = Json::Str(S); return IsHex64(&J); }

/** Exactly tcp://127.0.0.1:<1..65535 without a leading zero>/<64 lower case hex>. */
inline bool ParseControl(const std::string& V, int& Port, std::string& Nonce)
{
	const std::string Prefix = "tcp://127.0.0.1:";
	if (V.compare(0, Prefix.size(), Prefix) != 0) return false;
	std::size_t Slash = V.find('/', Prefix.size());
	if (Slash == std::string::npos) return false;
	std::string P = V.substr(Prefix.size(), Slash - Prefix.size());
	if (P.empty() || P.size() > 5 || P[0] == '0') return false;
	for (char C : P) if (C < '0' || C > '9') return false;
	int N = std::stoi(P);
	if (N < 1 || N > 65535) return false;
	std::string H = V.substr(Slash + 1);
	if (!IsHex64(H)) return false;
	Port = N;
	Nonce = H;
	return true;
}

inline bool ShouldActivate(const std::function<std::string(const char*)>& Env, const std::string& Platform, bool SwitchedOff)
{
	if (SwitchedOff || Platform != "desktop") return false;
	if (Env("RAVENSIGHT_PLAYTEST_TOKEN").empty() || Env("RAVENSIGHT_PLAYTEST_RUN_ID").empty()) return false;
	int Port = 0;
	std::string Nonce;
	return ParseControl(Env("RAVENSIGHT_PLAYTEST_CONTROL"), Port, Nonce);
}

namespace Detail {
inline std::string HexDecode(const std::string& H)
{
	std::string Out;
	for (std::size_t I = 0; I + 1 < H.size(); I += 2) Out += char(std::stoi(H.substr(I, 2), nullptr, 16));
	return Out;
}
} // namespace Detail

/** proof(label, challenge): HMAC-SHA256 keyed with the nonce's bytes over "label|challenge", lower case hex. */
inline std::string Proof(const std::string& NonceHex, const std::string& Label, const std::string& Challenge)
{
	return ::ravensight::detail::hmac_sha256_hex(Detail::HexDecode(NonceHex), Label + "|" + Challenge);
}

/** Constant time comparison of two well formed hex strings. */
inline bool SameHex(const Json* A, const std::string& B)
{
	if (!IsHex64(A) || !IsHex64(B) || A->S.size() != B.size()) return false;
	unsigned Diff = 0;
	for (std::size_t I = 0; I < B.size(); ++I) Diff |= unsigned(static_cast<unsigned char>(A->S[I]) ^ static_cast<unsigned char>(B[I]));
	return Diff == 0;
}

/** Step 3: the game's check of the runner's answer. The game_proof to send, or "" to close. */
inline std::string VerifyRunnerAnswer(const Json& M, const std::string& NonceHex, const std::string& GameChallenge)
{
	const Json* V = M.Get("jsonrpc");
	if (!M.IsObj() || !V || V->K != Json::Kind::String || V->S != "2.0" || M.Has("method")) return "";
	auto Id = IntOf(M.Get("id"));
	if (!Id || *Id != 0) return "";
	const Json* R = M.Get("result");
	if (!R || !R->IsObj()) return "";
	auto P = IntOf(R->Get("protocol"));
	if (!P || *P != Protocol) return "";
	if (!SameHex(R->Get("runner_proof"), Proof(NonceHex, "runner", GameChallenge))) return "";
	const Json* Rc = R->Get("runner_challenge");
	if (!IsHex64(Rc) || Rc->S == GameChallenge) return "";
	return Proof(NonceHex, "game", Rc->S);
}

// --- The 3D view (contract section 9) ------------------------------------------

constexpr std::size_t View3dMaxBytes = 4096;
constexpr std::size_t View3dMaxNameChars = 64;
constexpr double View3dMaxAbs = 1000000.0;
constexpr double View3dMinDirection = 0.000001;
constexpr int View3dDecimals = 3;

/** Rounded to 3 decimals, half away from zero, never -0. */
inline double Round3(double V) { return std::round(V * 1000.0) / 1000.0 + 0.0; }

/**
 * A name without control characters (below U+0020, and U+007F), cut to 64
 * code points. UTF-8 in and out: a sequence is never split, and a byte that
 * is not part of a well formed sequence is dropped.
 */
inline std::string CleanName(const std::string& S)
{
	std::string Out;
	std::size_t Count = 0;
	for (std::size_t I = 0; I < S.size() && Count < View3dMaxNameChars;)
	{
		const unsigned char C = static_cast<unsigned char>(S[I]);
		const std::size_t N = C < 0x80 ? 1 : (C >> 5) == 0x6 ? 2 : (C >> 4) == 0xE ? 3 : (C >> 3) == 0x1E ? 4 : 0;
		bool Whole = N > 0 && I + N <= S.size();
		for (std::size_t K = 1; Whole && K < N; ++K) Whole = (static_cast<unsigned char>(S[I + K]) >> 6) == 0x2;
		if (!Whole) { ++I; continue; }
		if (!(N == 1 && (C < 0x20 || C == 0x7f)))
		{
			Out.append(S, I, N);
			++Count;
		}
		I += N;
	}
	return Out;
}

/** The view3d object the SDK answers (vectors view3d.encode), or nullopt for no view (JSON null). */
inline std::optional<Json> EncodeView3d(const std::optional<::ravensight::View3d>& In)
{
	if (!In) return std::nullopt;
	const ::ravensight::View3d& V = *In;
	bool Bad = false;
	auto Vec = [&Bad](const std::array<double, 3>& A) {
		Json J = Json::Arr();
		for (double N : A)
		{
			if (!std::isfinite(N) || std::fabs(N) > View3dMaxAbs) { Bad = true; return Json::Arr(); }
			J.A.push_back(Json::Num(Round3(N)));
		}
		return J;
	};
	auto Unit = [&Bad, &Vec](const std::array<double, 3>& A) {
		Json J = Vec(A);
		if (Bad) return J;
		const double L = std::sqrt(A[0] * A[0] + A[1] * A[1] + A[2] * A[2]);
		if (!(L >= View3dMinDirection)) { Bad = true; return J; }
		J = Json::Arr();
		for (double N : A) J.A.push_back(Json::Num(Round3(N / L)));
		return J;
	};
	Json Out = Json::Obj();
	Json& Cam = Out["camera"];
	Cam["position"] = Vec(V.camera_position);
	Cam["forward"] = Unit(V.camera_forward);
	Cam["up"] = Unit(V.camera_up);
	Cam["obstructed"] = Json::Boolean(V.obstructed);
	if (V.obstructed)
	{
		const std::string By = CleanName(V.obstructed_by);
		if (!By.empty()) Cam["obstructed_by"] = Json::Str(By);
	}
	if (V.player)
	{
		Json& P = Out["player"];
		const std::string Name = CleanName(V.player->name);
		P["name"] = Json::Str(Name.empty() ? "player" : Name);
		P["position"] = Vec(V.player->position);
		P["velocity"] = Vec(V.player->velocity);
		P["grounded"] = Json::Boolean(V.player->grounded);
		P["against_wall"] = Json::Boolean(V.player->against_wall);
	}
	if (V.world)
	{
		const Json Min = Vec(V.world->min), Max = Vec(V.world->max);
		if (!Bad && Min.A[0].N <= Max.A[0].N && Min.A[1].N <= Max.A[1].N && Min.A[2].N <= Max.A[2].N)
		{
			Out["world"]["min"] = Min;
			Out["world"]["max"] = Max;
		}
	}
	Out["game_paused"] = Json::Boolean(V.game_paused);
	if (Bad || WriteJson(Out).size() > View3dMaxBytes) return std::nullopt;
	return Out;
}

// --- Game frames (contract section 11) ------------------------------------------

constexpr std::size_t FrameChunkBytes = 36864;
constexpr std::size_t FrameMaxBytes = 16777216;
constexpr int FrameMaxSide = 16384;
constexpr double FrameCaptureGuardMs = 2000.0;

/** Standard base64 (RFC 4648, "+" and "/", padded). */
inline std::string Base64(const std::uint8_t* Data, std::size_t Size)
{
	static const char Table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string Out;
	Out.reserve((Size + 2) / 3 * 4);
	std::size_t I = 0;
	for (; I + 3 <= Size; I += 3)
	{
		const unsigned V = (unsigned(Data[I]) << 16) | (unsigned(Data[I + 1]) << 8) | unsigned(Data[I + 2]);
		Out += Table[(V >> 18) & 63]; Out += Table[(V >> 12) & 63]; Out += Table[(V >> 6) & 63]; Out += Table[V & 63];
	}
	if (Size - I == 1)
	{
		const unsigned V = unsigned(Data[I]) << 16;
		Out += Table[(V >> 18) & 63]; Out += Table[(V >> 12) & 63]; Out += "==";
	}
	else if (Size - I == 2)
	{
		const unsigned V = (unsigned(Data[I]) << 16) | (unsigned(Data[I + 1]) << 8);
		Out += Table[(V >> 18) & 63]; Out += Table[(V >> 12) & 63]; Out += Table[(V >> 6) & 63]; Out += '=';
	}
	return Out;
}

/** A frame the SDK may keep: sides 1 to 16,384, 1 to 16,777,216 bytes. */
inline bool FrameInLimits(const ::ravensight::Frame& F)
{
	return F.width >= 1 && F.width <= FrameMaxSide && F.height >= 1 && F.height <= FrameMaxSide &&
		!F.png.empty() && F.png.size() <= FrameMaxBytes;
}

/**
 * Where a deferred frame provider hands its PNG back. The callback the game
 * holds keeps only this slot alive, never the core: a late call (after the
 * guard, after the runner went away) lands in a closed slot and is dropped.
 */
struct FrameSlot {
	bool Open = true;
	bool Delivered = false;
	std::optional<::ravensight::Frame> Image;
};

// --- The time core --------------------------------------------------------------

class TimeCore {
public:
	static constexpr long long TimeoutDefault = 30000, TimeoutMin = 1000, TimeoutMax = 300000, AdvanceMin = 1, AdvanceMax = 10000;
	static constexpr double GuardExtra = 5000.0;

	explicit TimeCore(double InitialScale = 1.0, std::function<bool(double)> Apply = nullptr)
		: Scale(InitialScale), Initial(InitialScale), ApplyFn(std::move(Apply)) {}

	bool Paused = false;
	double Scale = 1.0;
	double Initial = 1.0;
	double ClockMs = 0.0;
	long long Frames = 0;

	/**
	 * The game's 3D view for `state` with `view3d: true` (contract section 9);
	 * empty when the game offers none. Called on the thread that ticks the
	 * channel. nullopt is no view right now; a provider that throws answers
	 * no view too.
	 */
	std::function<std::optional<::ravensight::View3d>()> ViewProvider;

	/**
	 * The game's frames (contract section 11): an immediate provider answers
	 * inside the request, a deferred one is handed a callback and answers on
	 * a later Frame(). Called on the thread that ticks the channel. Set at
	 * most one; with neither, `frame` is an unknown method.
	 */
	std::function<std::optional<::ravensight::Frame>()> FrameProvider;
	std::function<void(::ravensight::FrameCallback)> DeferredFrameProvider;
	bool OffersFrame() const { return static_cast<bool>(FrameProvider) || static_cast<bool>(DeferredFrameProvider); }

	double EngineScale() const { return Paused ? 0.0 : Scale; }
	bool Busy() const { return Adv.has_value() || Capture.has_value(); }
	Json State() const
	{
		Json J = Json::Obj();
		J["paused"] = Json::Boolean(Paused);
		J["scale"] = Json::Num(Scale);
		J["clock_ms"] = Json::Num(ClockMs);
		J["frame"] = Json::Num(double(Frames));
		return J;
	}
	std::vector<Json> Take() { std::vector<Json> T; T.swap(Out); return T; }

	/** The answer, or nullopt when deferred (advance answers from Frame). */
	std::optional<Json> Handle(const Json& R)
	{
		auto Id = IntOf(R.Get("id"));
		const Json* M = R.Get("method");
		if (!R.IsObj() || !Id || !M || M->K != Json::Kind::String) return Error(R.Get("id") ? *R.Get("id") : Json(), -32600, "invalid request");
		Json IdJ = Json::Num(double(*Id));
		Json Params = Json::Obj();
		if (R.Has("params"))
		{
			if (!R.Get("params")->IsObj()) return Error(IdJ, -32602, "params must be an object");
			Params = *R.Get("params");
		}
		long long T = TimeoutDefault;
		const std::string& Name = M->S;
		if (Name == "pause")
		{
			if (!Timeout(Params, T)) return Error(IdJ, -32602, "timeout_ms out of range");
			if (!Move(true, Scale)) return Error(IdJ, -32000, "the game refused to pause");
			Arm(T);
			return Ok(IdJ);
		}
		if (Name == "resume")
		{
			if (!Move(false, Scale)) return Error(IdJ, -32000, "the game refused to resume");
			WatchdogAt = -1;
			return Ok(IdJ);
		}
		if (Name == "time_scale")
		{
			const Json* S = Params.Get("scale");
			if (!S || S->K != Json::Kind::Number || !(S->N > 0.0) || S->N > 1.0) return Error(IdJ, -32602, "scale must be above 0 and at most 1");
			if (!Move(Paused, S->N)) return Error(IdJ, -32000, "the game refused the scale");
			return Ok(IdJ);
		}
		if (Name == "advance")
		{
			auto Ms = IntOf(Params.Get("ms"));
			if (!Ms || *Ms < AdvanceMin || *Ms > AdvanceMax) return Error(IdJ, -32602, "ms out of range");
			if (!Timeout(Params, T)) return Error(IdJ, -32602, "timeout_ms out of range");
			if (!Move(false, Scale)) return Error(IdJ, -32000, "the game refused to run");
			WatchdogAt = -1;
			Adv = Advance{IdJ, double(*Ms), T, ClockMs, RealNow, double(*Ms) / Scale + GuardExtra};
			return std::nullopt;
		}
		if (Name == "state")
		{
			const Json* Want = Params.Get("view3d");
			if (Want && Want->K != Json::Kind::Bool) return Error(IdJ, -32602, "view3d must be true or false");
			if (Paused && WatchdogAt >= 0) Arm(TimeoutMs);
			Json A = Ok(IdJ);
			if (Want && Want->B && ViewProvider)
			{
				std::optional<::ravensight::View3d> View;
				try { View = ViewProvider(); } catch (...) { View.reset(); }
				const std::optional<Json> Encoded = EncodeView3d(View);
				A["result"]["view3d"] = Encoded ? *Encoded : Json();
			}
			return A;
		}
		if (Name == "frame" && OffersFrame()) return HandleFrame(IdJ, Params);
		return Error(IdJ, -32601, "unknown method");
	}

	/** One frame: real ms, and game ms when the engine knows it (negative: from the scale). */
	void Frame(double RealMs, double ScaledMs = -1.0)
	{
		RealNow += RealMs;
		Frames += 1;
		ClockMs += ScaledMs >= 0.0 ? ScaledMs : (Paused ? 0.0 : RealMs * Scale);
		if (Adv)
		{
			if (ClockMs - Adv->StartClock >= Adv->Ms) Finish(false);
			else if (RealNow - Adv->StartReal >= Adv->Guard) Finish(true);
			return;
		}
		if (Capture)
		{
			if (Capture->Slot->Delivered) FinishCapture(std::move(Capture->Slot->Image));
			else if (RealNow - Capture->StartReal >= FrameCaptureGuardMs) FinishCapture(std::nullopt);
		}
		if (Paused && WatchdogAt >= 0 && RealNow >= WatchdogAt)
		{
			// Unconditional (contract section 4, rule 1): the handler is asked
			// once and the pause ends whatever it answers.
			const bool Refused = ForceRun(Scale);
			WatchdogAt = -1;
			Json N = Json::Obj();
			N["jsonrpc"] = Json::Str("2.0");
			N["method"] = Json::Str("auto_resumed");
			N["params"]["reason"] = Json::Str("timeout");
			N["params"]["clock_ms"] = Json::Num(ClockMs);
			N["params"]["handler_refused"] = Json::Boolean(Refused);
			Out.push_back(N);
		}
	}

	/** The runner is gone: the game's own clock comes back, whatever the handler answers. */
	void DisconnectRunner()
	{
		Adv.reset();
		if (Capture) { Capture->Slot->Open = false; Capture.reset(); }
		WatchdogAt = -1;
		ForceRun(Initial);
	}

	/** The id of the frame kept for chunks, 0 before the first capture. */
	long long CurrentFrameId() const { return FrameId; }

private:
	struct Advance { Json Id; double Ms; long long Timeout; double StartClock; double StartReal; double Guard; };
	struct PendingCapture { Json Id; double StartReal; std::shared_ptr<FrameSlot> Slot; };
	std::optional<PendingCapture> Capture;
	std::vector<std::uint8_t> FramePng;
	int FrameWidth = 0, FrameHeight = 0;
	long long FrameId = 0;

	/** {id, offset, data} of the current frame from Offset (width, height and bytes too for a capture). */
	Json FrameChunk(std::size_t Offset, bool WithSize) const
	{
		Json F = Json::Obj();
		F["id"] = Json::Num(double(FrameId));
		if (WithSize)
		{
			F["width"] = Json::Num(FrameWidth);
			F["height"] = Json::Num(FrameHeight);
			F["bytes"] = Json::Num(double(FramePng.size()));
		}
		F["offset"] = Json::Num(double(Offset));
		const std::size_t Count = std::min(FrameChunkBytes, FramePng.size() - Offset);
		F["data"] = Json::Str(Base64(FramePng.data() + Offset, Count));
		return F;
	}

	/** The capture's answer: keeps a frame in limits as the current one, else frame null and nothing changes. */
	Json CaptureAnswer(const Json& Id, std::optional<::ravensight::Frame> Image)
	{
		Json A = Ok(Id);
		if (Image && FrameInLimits(*Image))
		{
			FramePng = std::move(Image->png);
			FrameWidth = Image->width;
			FrameHeight = Image->height;
			FrameId += 1;
			A["result"]["frame"] = FrameChunk(0, true);
		}
		else A["result"]["frame"] = Json();
		return A;
	}

	void FinishCapture(std::optional<::ravensight::Frame> Image)
	{
		PendingCapture Done = std::move(*Capture);
		Capture.reset();
		Done.Slot->Open = false;
		Out.push_back(CaptureAnswer(Done.Id, std::move(Image)));
	}

	/** `frame`: a capture (no id and no offset) or a chunk of the current frame. */
	std::optional<Json> HandleFrame(const Json& IdJ, const Json& Params)
	{
		const bool HasId = Params.Has("id"), HasOffset = Params.Has("offset");
		if (HasId || HasOffset)
		{
			const auto Id = IntOf(Params.Get("id"));
			const auto Offset = IntOf(Params.Get("offset"));
			if (!HasId || !HasOffset || !Id || !Offset || FrameId == 0 || *Id != FrameId || *Offset < 0 ||
				static_cast<unsigned long long>(*Offset) >= FramePng.size())
				return Error(IdJ, -32602, "id must be the current frame and offset inside it");
			if (Paused && WatchdogAt >= 0) Arm(TimeoutMs);
			Json A = Ok(IdJ);
			A["result"]["frame"] = FrameChunk(static_cast<std::size_t>(*Offset), false);
			return A;
		}
		if (Paused && WatchdogAt >= 0) Arm(TimeoutMs);
		if (FrameProvider)
		{
			std::optional<::ravensight::Frame> Image;
			try { Image = FrameProvider(); } catch (...) { Image.reset(); }
			return CaptureAnswer(IdJ, std::move(Image));
		}
		auto Slot = std::make_shared<FrameSlot>();
		::ravensight::FrameCallback Deliver = [Slot](std::optional<::ravensight::Frame> Image) {
			if (!Slot->Open || Slot->Delivered) return;
			Slot->Delivered = true;
			Slot->Image = std::move(Image);
		};
		try { DeferredFrameProvider(Deliver); }
		catch (...)
		{
			Slot->Open = false;
			return CaptureAnswer(IdJ, std::nullopt);
		}
		if (Slot->Delivered)
		{
			Slot->Open = false;
			return CaptureAnswer(IdJ, std::move(Slot->Image));
		}
		Capture = PendingCapture{IdJ, RealNow, Slot};
		return std::nullopt;
	}
	std::function<bool(double)> ApplyFn;
	std::vector<Json> Out;
	std::optional<Advance> Adv;
	double RealNow = 0.0;
	double WatchdogAt = -1.0;
	long long TimeoutMs = TimeoutDefault;

	static Json Error(const Json& Id, int Code, const char* Message)
	{
		Json J = Json::Obj();
		J["jsonrpc"] = Json::Str("2.0");
		J["id"] = Id;
		J["error"]["code"] = Json::Num(Code);
		J["error"]["message"] = Json::Str(Message);
		return J;
	}
	Json Ok(const Json& Id) const
	{
		Json J = Json::Obj();
		J["jsonrpc"] = Json::Str("2.0");
		J["id"] = Id;
		J["result"] = State();
		return J;
	}
	static bool Timeout(const Json& Params, long long& T)
	{
		if (!Params.Has("timeout_ms")) { T = TimeoutDefault; return true; }
		auto V = IntOf(Params.Get("timeout_ms"));
		if (!V || *V < TimeoutMin || *V > TimeoutMax) return false;
		T = *V;
		return true;
	}
	void Arm(long long T) { TimeoutMs = T; WatchdogAt = RealNow + double(T); }
	/** Asks the game's handler (when the scale it runs at changes); false when it refused or threw. */
	bool Ask(double Target)
	{
		if (!ApplyFn || std::fabs(Target - EngineScale()) <= 1e-9) return true;
		try { return ApplyFn(Target); } catch (...) { return false; }
	}
	/** A runner's request: a refusal leaves the state as it was. */
	bool Move(bool NewPaused, double NewScale)
	{
		if (!Ask(NewPaused ? 0.0 : NewScale)) return false;
		Paused = NewPaused;
		Scale = NewScale;
		return true;
	}
	/** The watchdog or a lost runner: runs at NewScale whatever the handler says. True when it refused. */
	bool ForceRun(double NewScale)
	{
		const bool Refused = !Ask(NewScale);
		Paused = false;
		Scale = NewScale;
		return Refused;
	}
	void Finish(bool CutShort)
	{
		Advance Done = *Adv;
		Adv.reset();
		Move(true, Scale);
		Arm(Done.Timeout);
		Json R = State();
		R["advanced_ms"] = Json::Num(ClockMs - Done.StartClock);
		if (CutShort) R["cut_short"] = Json::Boolean(true);
		Json J = Json::Obj();
		J["jsonrpc"] = Json::Str("2.0");
		J["id"] = Done.Id;
		J["result"] = R;
		Out.push_back(J);
	}
};

// --- What the hello says ---------------------------------------------------------

struct HelloMode {
	std::string PauseMode;    // "engine", "callback" or "none"
	std::string Unscaled;     // "keeps_running", "stops" or "unknown"
	bool Capable = false;     // true: the five capabilities, false: []
	bool OfferView3d = false; // true: "view3d" after "state" (contract section 9)
	bool OfferFrame = false;  // true: "frame" last (contract section 11)
};

/**
 * pause_mode, unscaled_time and capabilities for the hello (contract section 3,
 * vectors hello_modes.cases). Plain C++ has no engine clock (EngineClock false):
 * without a handler the hello says "none", "unknown" and [] whatever the game declared.
 */
inline HelloMode HelloModeFor(bool EngineClock, bool Handler, bool UnscaledTimeStops, bool ViewProvider = false, bool FrameProvider = false)
{
	// A "none" hello lists nothing, so it never offers the view or frames (vectors view3d.hello, frame.hello).
	if (!EngineClock && !Handler) return HelloMode{"none", "unknown", false, false, false};
	return HelloMode{Handler ? "callback" : "engine", Handler && UnscaledTimeStops ? "stops" : "keeps_running", true, ViewProvider, FrameProvider};
}

// --- The game's end of the line protocol (no sockets) ------------------------------

/**
 * Feed it bytes from the runner with Receive() and call Tick() every frame;
 * it calls Send(line) for each line to write and Closed becomes true when the
 * channel must close (the caller then drops the socket). The engine layer
 * owns the socket; this owns every rule.
 */
class Channel {
public:
	Channel(std::string Nonce, std::string RunId, std::string Challenge, std::shared_ptr<TimeCore> InCore, std::function<void(const std::string&)> InSend)
		: Core(std::move(InCore)), NonceHex(std::move(Nonce)), Run(std::move(RunId)), GameChallenge(std::move(Challenge)), SendFn(std::move(InSend)) {}

	std::shared_ptr<TimeCore> Core;
	bool Authenticated = false;
	bool Closed = false;

	/** Step 1, once connected. */
	void SayHello(const std::string& Sdk, const std::string& SdkVersion, const std::string& Engine, const std::string& PauseMode, const std::string& Unscaled, bool Capable = true, bool OfferView3d = false, bool OfferFrame = false)
	{
		Json H = Json::Obj();
		H["jsonrpc"] = Json::Str("2.0");
		H["id"] = Json::Num(0);
		H["method"] = Json::Str("hello");
		Json& P = H["params"];
		P["protocol"] = Json::Num(Protocol);
		P["game_challenge"] = Json::Str(GameChallenge);
		P["run_id"] = Json::Str(Run);
		P["sdk"] = Json::Str(Sdk);
		P["sdk_version"] = Json::Str(SdkVersion);
		P["engine"] = Json::Str(Engine);
		Json Caps = Json::Arr();
		if (Capable) for (const char* C : {"pause", "resume", "time_scale", "advance", "state"}) Caps.A.push_back(Json::Str(C));
		if (Capable && OfferView3d) Caps.A.push_back(Json::Str("view3d"));
		if (Capable && OfferFrame) Caps.A.push_back(Json::Str("frame"));
		P["capabilities"] = Caps;
		P["pause_mode"] = Json::Str(PauseMode);
		P["unscaled_time"] = Json::Str(Unscaled);
		P["clock_ms"] = Json::Num(Core->ClockMs);
		P["frame"] = Json::Num(double(Core->Frames));
		Send(H);
	}

	void Receive(const std::string& Bytes)
	{
		if (Closed) return;
		Buffer += Bytes;
		std::size_t End;
		while (!Closed && (End = Buffer.find('\n')) != std::string::npos)
		{
			if (End > MaxLineBytes) { Close(); return; }
			std::string Line = Buffer.substr(0, End);
			Buffer.erase(0, End + 1);
			auto M = ParseJson(Line);
			if (!M || !M->IsObj()) { Close(); return; }
			if (!Authenticated)
			{
				std::string GameProof = VerifyRunnerAnswer(*M, NonceHex, GameChallenge);
				if (GameProof.empty()) { Close(); return; }
				Json P = Json::Obj();
				P["jsonrpc"] = Json::Str("2.0");
				P["method"] = Json::Str("hello_proof");
				P["params"]["game_proof"] = Json::Str(GameProof);
				Send(P);
				Authenticated = true;
				continue;
			}
			Queue.push_back(*M);
		}
		if (Buffer.size() > MaxLineBytes) Close();
	}

	void Tick(double RealMs, double ScaledMs = -1.0)
	{
		if (Closed) return;
		Core->Frame(RealMs, ScaledMs);
		for (const Json& M : Core->Take()) Send(M);
		while (Authenticated && !Closed && !Core->Busy() && !Queue.empty())
		{
			Json R = Queue.front();
			Queue.erase(Queue.begin());
			if (auto A = Core->Handle(R)) Send(*A);
		}
	}

	/** Ends the channel for good and gives the game its own clock back. */
	void Close()
	{
		if (Closed) return;
		Closed = true;
		Core->DisconnectRunner();
	}

private:
	std::string NonceHex, Run, GameChallenge, Buffer;
	std::function<void(const std::string&)> SendFn;
	std::vector<Json> Queue;
	void Send(const Json& J) { if (!Closed) SendFn(WriteJson(J) + "\n"); }
};

/**
 * 32 bytes from the operating system's cryptographic random source, as hex:
 * BCryptGenRandom on Windows, getentropy on macOS and on Linux (glibc 2.25 or
 * later, which reads getrandom), else /dev/urandom. Never a weaker fallback:
 * "" when the source failed, and the hook then stays off.
 */
inline std::string NewChallenge()
{
	unsigned char Bytes[32];
	if (!::ravensight::detail::os_random_bytes(Bytes, sizeof Bytes)) return "";
	static const char Hex[] = "0123456789abcdef";
	std::string Out;
	for (unsigned char B : Bytes) { Out += Hex[B >> 4]; Out += Hex[B & 0xF]; }
	return Out;
}

} // namespace playtest
} // namespace ravensight
