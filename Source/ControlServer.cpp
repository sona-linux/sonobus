// SPDX-License-Identifier: GPLv3-or-later WITH Appstore-exception
//
// ControlServer: see ControlServer.h and doc/control-socket.md.

#include "ControlServer.h"

#if JUCE_LINUX || JUCE_MAC || JUCE_BSD
 #define SONO_CONTROL_SOCKET_SUPPORTED 1
 #include <sys/socket.h>
 #include <sys/stat.h>
 #include <sys/types.h>
 #include <sys/un.h>
 #include <poll.h>
 #include <unistd.h>
 #include <fcntl.h>
 #include <errno.h>
 #include <string.h>
#else
 #define SONO_CONTROL_SOCKET_SUPPORTED 0
#endif

using namespace juce;

#if defined(JucePlugin_VersionString)
 #define SONO_CONTROL_VERSION JucePlugin_VersionString
#else
 #define SONO_CONTROL_VERSION ""
#endif

namespace {

constexpr size_t maxLineBytes = 256 * 1024;        // a longer request line drops the client
constexpr size_t maxQueuedBytes = 8 * 1024 * 1024; // a client that never reads is dropped

var makeObject() { return var(new DynamicObject()); }

void put(var & obj, const Identifier & key, const var & value)
{
    if (auto * o = obj.getDynamicObject()) o->setProperty(key, value);
}

var errorReply(const String & message)
{
    auto r = makeObject();
    put(r, "ok", false);
    put(r, "error", message);
    return r;
}

var okReply()
{
    auto r = makeObject();
    put(r, "ok", true);
    return r;
}

bool has(const var & req, const Identifier & key)
{
    if (auto * o = req.getDynamicObject()) return o->hasProperty(key);
    return false;
}

float toDb(float gain)
{
    return Decibels::gainToDecibels(gain, -100.0f);
}

// JSON cannot carry infinity or NaN; keep numbers finite and tidy
double tidy(double v, double fallback = 0.0)
{
    if (std::isnan(v) || std::isinf(v)) return fallback;
    return std::round(v * 100.0) / 100.0;
}

float meterDb(const foleys::LevelMeterSource * src)
{
    if (src == nullptr) return -100.0f;
    float level = 0.0f;
    for (int ch = 0; ch < src->getNumChannels(); ++ch)
        level = jmax(level, src->getRMSLevel(ch));
    return toDb(level);
}

const char * bufferModeName(SonobusAudioProcessor::AutoNetBufferMode mode)
{
    switch (mode) {
        case SonobusAudioProcessor::AutoNetBufferModeOff: return "manual";
        case SonobusAudioProcessor::AutoNetBufferModeAutoIncreaseOnly: return "auto-increase";
        case SonobusAudioProcessor::AutoNetBufferModeAutoFull: return "auto";
        case SonobusAudioProcessor::AutoNetBufferModeInitAuto: return "initial-auto";
    }
    return "auto";
}

bool parseBufferMode(const String & name, SonobusAudioProcessor::AutoNetBufferMode & mode)
{
    auto n = name.trim().toLowerCase();
    if (n == "manual" || n == "off") { mode = SonobusAudioProcessor::AutoNetBufferModeOff; return true; }
    if (n == "auto-increase" || n == "auto-up") { mode = SonobusAudioProcessor::AutoNetBufferModeAutoIncreaseOnly; return true; }
    if (n == "auto" || n == "auto-full") { mode = SonobusAudioProcessor::AutoNetBufferModeAutoFull; return true; }
    if (n == "initial-auto" || n == "init-auto") { mode = SonobusAudioProcessor::AutoNetBufferModeInitAuto; return true; }
    return false;
}

// a gain given either as "gain" (linear, 1.0 = unchanged) or "gain_db"
bool readGain(const var & req, float & gain, float maxGain, String & error)
{
    if (has(req, "gain_db")) {
        gain = Decibels::decibelsToGain((float) (double) req["gain_db"], -100.0f);
    } else if (has(req, "gain")) {
        gain = (float) (double) req["gain"];
    } else {
        return false;
    }
    if (gain < 0.0f || gain > maxGain) {
        error = "gain must be between 0 and " + String(maxGain, 2) + " (" + String(toDb(maxGain), 1) + " dB)";
        return false;
    }
    return true;
}

// lower case letters and digits only: "PCM 16 bit" -> "pcm16bit"
String squash(const String & text)
{
    String out;
    for (auto c : text.toLowerCase())
        if (CharacterFunctions::isLetterOrDigit(c)) out << String::charToString(c);
    return out;
}

const char * sendChannelsName(int value)
{
    switch (value) {
        case 1: return "mono";
        case 2: return "stereo";
        default: return "match";
    }
}

bool parseSendChannels(const var & v, int & value)
{
    if (v.isInt() || v.isInt64() || v.isDouble()) {
        value = (int) v;
        return value >= 0 && value <= 2;
    }
    auto n = squash(v.toString());
    if (n == "match" || n == "matchinputs" || n == "auto") { value = 0; return true; }
    if (n == "mono") { value = 1; return true; }
    if (n == "stereo") { value = 2; return true; }
    return false;
}

const char * recordFormatName(SonobusAudioProcessor::RecordFileFormat fmt)
{
    switch (fmt) {
        case SonobusAudioProcessor::FileFormatWAV: return "wav";
        case SonobusAudioProcessor::FileFormatOGG: return "ogg";
        default: return "flac";
    }
}

// what to record: "mix", "self", "mix-minus-self", "individual", as a list or
// a string with commas; returns false (with an error) for anything else
bool parseRecordWhat(const var & what, uint32 & options, String & error)
{
    StringArray names;
    if (what.isArray()) {
        for (auto & w : *what.getArray()) names.add(w.toString());
    } else if (what.toString().isNotEmpty()) {
        names.addTokens(what.toString(), ", ", "");
    }
    options = 0;
    for (auto w : names) {
        w = w.trim().toLowerCase();
        if (w.isEmpty()) continue;
        if (w == "mix") options |= SonobusAudioProcessor::RecordMix;
        else if (w == "self") options |= SonobusAudioProcessor::RecordSelf;
        else if (w == "mix-minus-self") options |= SonobusAudioProcessor::RecordMixMinusSelf;
        else if (w == "individual") options |= SonobusAudioProcessor::RecordIndividualUsers;
        else {
            error = "Unknown recording choice: " + w + " (mix, self, mix-minus-self, individual)";
            return false;
        }
    }
    return true;
}

var recordWhatList(uint32 options)
{
    Array<var> list;
    if (options & SonobusAudioProcessor::RecordMix) list.add("mix");
    if (options & SonobusAudioProcessor::RecordMixMinusSelf) list.add("mix-minus-self");
    if (options & SonobusAudioProcessor::RecordSelf) list.add("self");
    if (options & SonobusAudioProcessor::RecordIndividualUsers) list.add("individual");
    return list;
}

var chatToVar(const SBChatEvent & e)
{
    auto v = makeObject();
    put(v, "type", e.type == SBChatEvent::SelfType ? "self" : (e.type == SBChatEvent::SystemType ? "system" : "user"));
    put(v, "from", e.from);
    put(v, "message", e.message);
    put(v, "group", e.group);
    put(v, "to", e.targets);
    put(v, "private", e.targets.isNotEmpty());
    return v;
}

} // namespace


//==============================================================================

ControlServer::ControlServer(SonobusAudioProcessor & p, const String & path, Hooks h)
    : Thread("SonoBusControlSocket"), processor(p), socketPath(path), hooks(std::move(h))
{
    if (socketPath.isEmpty())
        socketPath = getDefaultSocketPath();
}

ControlServer::~ControlServer()
{
    processor.removeClientListener(this);
    stopTimer();

    signalThreadShouldExit();
    wake();
    stopThread(3000);

#if SONO_CONTROL_SOCKET_SUPPORTED
    {
        const ScopedLock sl(clientsLock);
        for (auto & c : clients) ::close(c.second.fd);
        clients.clear();
    }
    if (listenFd >= 0) ::close(listenFd);
    if (wakePipe[0] >= 0) ::close(wakePipe[0]);
    if (wakePipe[1] >= 0) ::close(wakePipe[1]);
    if (createdSocketFile) ::unlink(socketPath.toRawUTF8());
#endif
}

String ControlServer::getDefaultSocketPath()
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    auto runtimeDir = SystemStats::getEnvironmentVariable("XDG_RUNTIME_DIR", {});
    if (runtimeDir.isNotEmpty() && File(runtimeDir).isDirectory())
        return File(runtimeDir).getChildFile("sonobus-control.sock").getFullPathName();
    return "/tmp/sonobus-control-" + String((int) ::getuid()) + ".sock";
#else
    return {};
#endif
}

bool ControlServer::start(String & errorMessage)
{
#if ! SONO_CONTROL_SOCKET_SUPPORTED
    errorMessage = "The control socket is not available on this system.";
    return false;
#else
    struct sockaddr_un addr;
    zerostruct(addr);
    addr.sun_family = AF_UNIX;

    auto pathUtf8 = socketPath.toStdString();
    if (pathUtf8.size() >= sizeof(addr.sun_path)) {
        errorMessage = "The control socket path is too long (at most " + String((int) sizeof(addr.sun_path) - 1) + " bytes): " + socketPath;
        return false;
    }
    memcpy(addr.sun_path, pathUtf8.c_str(), pathUtf8.size() + 1);

    // a socket file already there: in use by a running SonoBus, or left over
    struct stat st;
    if (::lstat(pathUtf8.c_str(), &st) == 0) {
        if (! S_ISSOCK(st.st_mode)) {
            errorMessage = "Something that is not a socket is in the way: " + socketPath;
            return false;
        }
        int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        bool inUse = probe >= 0 && ::connect(probe, (struct sockaddr *) &addr, sizeof(addr)) == 0;
        if (probe >= 0) ::close(probe);
        if (inUse) {
            errorMessage = "Another SonoBus is already using the control socket " + socketPath;
            return false;
        }
        ::unlink(pathUtf8.c_str()); // left over from a SonoBus that has gone
    }

    // the folder (only created if missing, and then private)
    File parent = File(socketPath).getParentDirectory();
    if (! parent.isDirectory()) {
        if (::mkdir(parent.getFullPathName().toRawUTF8(), 0700) != 0) {
            errorMessage = "Could not create the folder " + parent.getFullPathName();
            return false;
        }
    }

    listenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listenFd < 0) {
        errorMessage = "Could not create a socket: " + String(strerror(errno));
        return false;
    }

    // mode 600 from the very start: nobody else can connect, not even briefly
    auto oldMask = ::umask(0077);
    int bound = ::bind(listenFd, (struct sockaddr *) &addr, sizeof(addr));
    int bindErr = errno;
    ::umask(oldMask);

    if (bound != 0) {
        errorMessage = "Could not create the control socket " + socketPath + ": " + String(strerror(bindErr));
        ::close(listenFd);
        listenFd = -1;
        return false;
    }
    createdSocketFile = true;
    ::chmod(pathUtf8.c_str(), 0600);

    if (::listen(listenFd, 8) != 0) {
        errorMessage = "Could not listen on the control socket: " + String(strerror(errno));
        return false;
    }

    if (::pipe2(wakePipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        errorMessage = "Could not create a pipe: " + String(strerror(errno));
        return false;
    }

    processor.addClientListener(this);
    startThread();
    startTimer(100);
    return true;
#endif
}


//==============================================================================
// The socket thread

void ControlServer::wake()
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    if (wakePipe[1] >= 0) {
        char c = 1;
        auto ignored = ::write(wakePipe[1], &c, 1);
        ignoreUnused(ignored);
    }
#endif
}

void ControlServer::run()
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    std::vector<struct pollfd> fds;
    std::vector<int> ids;

    while (! threadShouldExit())
    {
        fds.clear();
        ids.clear();
        fds.push_back({ wakePipe[0], POLLIN, 0 });
        ids.push_back(0);
        fds.push_back({ listenFd, POLLIN, 0 });
        ids.push_back(0);
        {
            const ScopedLock sl(clientsLock);
            for (auto & c : clients) {
                short events = POLLIN;
                if (! c.second.outbuf.empty()) events |= POLLOUT;
                fds.push_back({ c.second.fd, events, 0 });
                ids.push_back(c.first);
            }
        }

        int n = ::poll(fds.data(), (nfds_t) fds.size(), 500);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (threadShouldExit()) break;
        if (n == 0) continue;

        if (fds[0].revents & POLLIN) {
            char buf[64];
            while (::read(wakePipe[0], buf, sizeof(buf)) > 0) {}
        }
        if (fds[1].revents & POLLIN)
            acceptClient();

        for (size_t i = 2; i < fds.size(); ++i) {
            auto re = fds[i].revents;
            if (re == 0) continue;
            int id = ids[i];
            bool keep = true;
            if (re & POLLIN) keep = readFromClient(id);
            else if (re & (POLLHUP | POLLERR | POLLNVAL)) keep = false;
            if (keep && (re & POLLOUT)) keep = writeToClient(id);
            if (! keep) closeClient(id);
        }
    }
#endif
}

void ControlServer::acceptClient()
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    for (;;) {
        int fd = ::accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) return;

       #if JUCE_LINUX || JUCE_BSD
        // only the user running SonoBus may control it
        struct ucred cred;
        socklen_t len = sizeof(cred);
        if (::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || cred.uid != ::geteuid()) {
            ::close(fd);
            continue;
        }
       #endif

        int id;
        {
            const ScopedLock sl(clientsLock);
            id = nextClientId++;
            Client c;
            c.fd = fd;
            clients[id] = std::move(c);
        }

        auto hello = makeObject();
        put(hello, "event", "hello");
        put(hello, "program", "SonoBus");
        put(hello, "version", SONO_CONTROL_VERSION);
        put(hello, "protocol", 1);
        sendTo(id, hello);
    }
#endif
}

bool ControlServer::readFromClient(int id)
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    char buf[16384];
    int fd;
    {
        const ScopedLock sl(clientsLock);
        auto it = clients.find(id);
        if (it == clients.end()) return false;
        fd = it->second.fd;
    }

    StringArray lines;
    for (;;) {
        auto got = ::recv(fd, buf, sizeof(buf), 0);
        if (got == 0) return false; // closed
        if (got < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            return false;
        }

        const ScopedLock sl(clientsLock);
        auto it = clients.find(id);
        if (it == clients.end()) return false;
        auto & in = it->second.inbuf;
        in.append(buf, (size_t) got);

        // split off every complete line
        for (;;) {
            auto * data = static_cast<const char *>(in.getData());
            auto size = in.getSize();
            const void * nl = memchr(data, '\n', size);
            if (nl == nullptr) break;
            auto lineLen = (size_t) (static_cast<const char *>(nl) - data);
            lines.add(String::fromUTF8(data, (int) lineLen).trim());
            in.removeSection(0, lineLen + 1);
        }
        if (in.getSize() > maxLineBytes) return false;
    }

    WeakReference<ControlServer> weak(this);
    for (auto & line : lines) {
        if (line.isEmpty()) continue;
        MessageManager::callAsync([weak, id, line]() {
            if (auto * self = weak.get())
                self->handleRequest(id, line);
        });
    }
    return true;
#else
    ignoreUnused(id);
    return false;
#endif
}

bool ControlServer::writeToClient(int id)
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    const ScopedLock sl(clientsLock);
    auto it = clients.find(id);
    if (it == clients.end()) return false;
    auto & c = it->second;
    while (! c.outbuf.empty()) {
        auto sent = ::send(c.fd, c.outbuf.data(), c.outbuf.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
        if (sent < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            if (errno == EINTR) continue;
            return false;
        }
        c.outbuf.erase(0, (size_t) sent);
    }
    return true;
#else
    ignoreUnused(id);
    return false;
#endif
}

void ControlServer::closeClient(int id)
{
#if SONO_CONTROL_SOCKET_SUPPORTED
    const ScopedLock sl(clientsLock);
    auto it = clients.find(id);
    if (it == clients.end()) return;
    ::close(it->second.fd);
    clients.erase(it);
#else
    ignoreUnused(id);
#endif
}


//==============================================================================
// Queueing replies and events (any thread)

void ControlServer::sendTo(int clientId, const var & message)
{
    auto text = JSON::toString(message, true).toStdString() + "\n";
    {
        const ScopedLock sl(clientsLock);
        auto it = clients.find(clientId);
        if (it == clients.end()) return;
        if (it->second.outbuf.size() + text.size() > maxQueuedBytes) {
           #if SONO_CONTROL_SOCKET_SUPPORTED
            ::shutdown(it->second.fd, SHUT_RDWR); // it stopped reading; let it go
           #endif
            return;
        }
        it->second.outbuf += text;
    }
    wake();
}

void ControlServer::broadcast(const var & message)
{
    auto text = JSON::toString(message, true).toStdString() + "\n";
    {
        const ScopedLock sl(clientsLock);
        for (auto & c : clients) {
            if (c.second.outbuf.size() + text.size() > maxQueuedBytes) {
               #if SONO_CONTROL_SOCKET_SUPPORTED
                ::shutdown(c.second.fd, SHUT_RDWR);
               #endif
                continue;
            }
            c.second.outbuf += text;
        }
    }
    wake();
}

void ControlServer::sendEvent(const String & name, DynamicObject::Ptr fields)
{
    var ev(fields != nullptr ? fields.get() : new DynamicObject());
    put(ev, "event", name);
    broadcast(ev);
}


//==============================================================================
// Events from SonoBus (network thread)

void ControlServer::aooClientConnected(SonobusAudioProcessor *, bool success, const String & errmesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("ok", success);
    if (errmesg.isNotEmpty()) f->setProperty("error", errmesg);
    sendEvent("connected", f);

    WeakReference<ControlServer> weak(this);
    MessageManager::callAsync([weak, success, errmesg]() {
        if (auto * self = weak.get()) self->onConnectResult(success, errmesg);
    });
}

void ControlServer::aooClientDisconnected(SonobusAudioProcessor *, bool success, const String & errmesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("ok", success);
    if (errmesg.isNotEmpty()) f->setProperty("error", errmesg);
    sendEvent("disconnected", f);
}

void ControlServer::aooClientLoginResult(SonobusAudioProcessor *, bool success, const String & errmesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("ok", success);
    if (errmesg.isNotEmpty()) f->setProperty("error", errmesg);
    sendEvent("login", f);
}

void ControlServer::aooClientGroupJoined(SonobusAudioProcessor *, bool success, const String & group, const String & errmesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("ok", success);
    f->setProperty("group", group);
    if (errmesg.isNotEmpty()) f->setProperty("error", errmesg);
    sendEvent("group_joined", f);
}

void ControlServer::aooClientGroupLeft(SonobusAudioProcessor *, bool success, const String & group, const String & errmesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("ok", success);
    f->setProperty("group", group);
    if (errmesg.isNotEmpty()) f->setProperty("error", errmesg);
    sendEvent("group_left", f);
}

void ControlServer::aooClientPeerPendingJoin(SonobusAudioProcessor *, const String & group, const String & user)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("user", user);
    sendEvent("peer_pending", f);
}

void ControlServer::aooClientPeerJoined(SonobusAudioProcessor *, const String & group, const String & user)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("user", user);
    sendEvent("peer_joined", f);
}

void ControlServer::aooClientPeerJoinFailed(SonobusAudioProcessor *, const String & group, const String & user)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("user", user);
    sendEvent("peer_join_failed", f);
}

void ControlServer::aooClientPeerJoinBlocked(SonobusAudioProcessor *, const String & group, const String & user, const String & address, int port)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("user", user);
    f->setProperty("address", address);
    f->setProperty("port", port);
    sendEvent("peer_join_blocked", f);
}

void ControlServer::aooClientPeerLeft(SonobusAudioProcessor *, const String & group, const String & user)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("user", user);
    sendEvent("peer_left", f);
}

void ControlServer::aooClientError(SonobusAudioProcessor *, const String & errmesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("message", errmesg);
    sendEvent("error", f);
}

void ControlServer::aooClientPeerChangedState(SonobusAudioProcessor *, const String & mesg)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("what", mesg);
    sendEvent("peer_changed", f);
}

void ControlServer::sbChatEventReceived(SonobusAudioProcessor *, const SBChatEvent & chatevent)
{
    addChatToHistory(chatevent);
    auto v = chatToVar(chatevent);
    put(v, "event", "chat");
    broadcast(v);
}

void ControlServer::peerBlockedInfoChanged(SonobusAudioProcessor *, const String & username, bool blocked)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("user", username);
    f->setProperty("blocked_us", blocked);
    sendEvent("peer_blocked", f);
}

void ControlServer::aooClientPublicGroupModified(SonobusAudioProcessor *, const String & group, int count, const String &)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("count", count);
    f->setProperty("removed", false);
    sendEvent("public_group", f);
}

void ControlServer::aooClientPublicGroupDeleted(SonobusAudioProcessor *, const String & group, const String &)
{
    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("group", group);
    f->setProperty("count", 0);
    f->setProperty("removed", true);
    sendEvent("public_group", f);
}

void ControlServer::addChatToHistory(const SBChatEvent & event)
{
    const ScopedLock sl(chatLock);
    chatHistory.add(event);
    if (chatHistory.size() > maxChatHistory)
        chatHistory.removeRange(0, chatHistory.size() - maxChatHistory);
}


//==============================================================================
// Message thread

void ControlServer::timerCallback()
{
    // level events for the clients that asked for them
    auto now = Time::getMillisecondCounter();
    Array<int> due;
    {
        const ScopedLock sl(clientsLock);
        for (auto & c : clients) {
            auto & cl = c.second;
            if (cl.levelsIntervalMs > 0 && now - cl.lastLevelsStamp >= (uint32) cl.levelsIntervalMs) {
                cl.lastLevelsStamp = now;
                due.add(c.first);
            }
        }
    }
    if (due.isEmpty()) return;

    auto snap = levelsSnapshot();
    put(snap, "event", "levels");
    for (auto id : due) sendTo(id, snap);
}

void ControlServer::handleRequest(int clientId, const String & line)
{
    var req;
    auto parsed = JSON::parse(line, req);
    var reply;

    if (parsed.failed() || ! req.isObject()) {
        reply = errorReply("Not a JSON object: " + parsed.getErrorMessage());
    } else {
        reply = dispatch(clientId, req);
    }

    if (req.isObject() && has(req, "id"))
        put(reply, "id", req["id"]);
    if (req.isObject() && has(req, "cmd"))
        put(reply, "cmd", req["cmd"]);

    sendTo(clientId, reply);
}

var ControlServer::dispatch(int clientId, const var & req)
{
    auto cmd = req["cmd"].toString().trim().toLowerCase();

    if (cmd == "help")               return cmdHelp();
    if (cmd == "status")             return cmdStatus();
    if (cmd == "connect")            return cmdConnect(req);
    if (cmd == "disconnect")         return cmdDisconnect();
    if (cmd == "leave")              return cmdLeave();
    if (cmd == "peers")              return cmdPeers();
    if (cmd == "set_peer")           return cmdSetPeer(req);
    if (cmd == "set_mic")            return cmdSetMic(req);
    if (cmd == "set_monitor")        return cmdSetMonitor(req);
    if (cmd == "set_output")         return cmdSetOutput(req);
    if (cmd == "set_default_buffer") return cmdSetDefaultBuffer(req);
    if (cmd == "set_metronome")      return cmdSetMetronome(req);
    if (cmd == "chat")               return cmdChat(req);
    if (cmd == "chat_history")       return cmdChatHistory(req);
    if (cmd == "record_start")       return cmdRecordStart(req);
    if (cmd == "record_stop")        return cmdRecordStop();
    if (cmd == "save_setup")         return cmdSaveSetup(req);
    if (cmd == "load_setup")         return cmdLoadSetup(req);
    if (cmd == "save_state")         return cmdSaveState();
    if (cmd == "audio")              return cmdAudio();
    if (cmd == "set_audio")          return cmdSetAudio(req);
    if (cmd == "watch_levels")       return cmdWatchLevels(clientId, req);
    if (cmd == "levels")             { auto r = levelsSnapshot(); put(r, "ok", true); return r; }
    if (cmd == "quit")               return cmdQuit();
    if (cmd == "formats")            return cmdFormats();
    if (cmd == "set_send")           return cmdSetSend(req);
    if (cmd == "reset_buffer")       return cmdResetBuffer(req);
    if (cmd == "set_recording")      return cmdSetRecording(req);
    if (cmd == "set_options")        return cmdSetOptions(req);
    if (cmd == "public_groups")      return cmdPublicGroups(req);

    if (cmd.isEmpty())
        return errorReply("No \"cmd\" given. Send {\"cmd\": \"help\"} for the list.");
    return errorReply("Unknown command: " + cmd + ". Send {\"cmd\": \"help\"} for the list.");
}

void ControlServer::setParam(const String & paramId, float plainValue)
{
    if (auto * param = processor.getValueTreeState().getParameter(paramId))
        param->setValueNotifyingHost(param->convertTo0to1(plainValue));
}

float ControlServer::getParam(const String & paramId) const
{
    if (auto * v = processor.getValueTreeState().getRawParameterValue(paramId))
        return v->load();
    return 0.0f;
}

int ControlServer::resolvePeer(const var & which, String & error) const
{
    const int count = processor.getNumberRemotePeers();

    if (which.isInt() || which.isInt64() || which.isDouble()) {
        int index = (int) which;
        if (index >= 0 && index < count) return index;
        error = "No person with index " + String(index) + " (there are " + String(count) + ")";
        return -1;
    }

    auto name = which.toString().trim();
    if (name.isEmpty()) {
        error = "Say which person with \"peer\": an index from \"peers\", or a name";
        return -1;
    }
    for (int i = 0; i < count; ++i)
        if (processor.getRemotePeerUserName(i) == name) return i;
    for (int i = 0; i < count; ++i)
        if (processor.getRemotePeerUserName(i).equalsIgnoreCase(name)) return i;

    error = "Nobody called \"" + name + "\" is in the group";
    return -1;
}

void ControlServer::onConnectResult(bool success, const String & errmesg)
{
    if (hooks.connectWithInfo) return; // the SonoBus window handles joining

    if (success) {
        if (pendingWatchPublic) {
            pendingWatchPublic = false;
            processor.setWatchPublicGroups(true);
        }
        if (pendingJoin) {
            pendingJoin = false;
            renameAttempts = 0;
            pendingConnection.timestamp = Time::getCurrentTime().toMilliseconds();
            processor.addRecentServerConnectionInfo(pendingConnection);
            processor.setWatchPublicGroups(false);
            processor.joinServerGroup(pendingConnection.groupName, pendingConnection.groupPassword, pendingConnection.groupIsPublic);
        }
        return;
    }

    // the same name is already connected: try "Name 2", "Name 3" like the window does
    if (pendingJoin && errmesg.containsIgnoreCase("access denied") && renameAttempts < 9) {
        ++renameAttempts;
        auto name = pendingConnection.userName;
        int space = name.lastIndexOf(" ");
        int number = space >= 0 ? name.substring(space + 1).getIntValue() : 0;
        if (number > 0) name = name.substring(0, space) + " " + String(number + 1);
        else name = name + " 2";
        pendingConnection.userName = name.trim();

        DynamicObject::Ptr f = new DynamicObject();
        f->setProperty("username", pendingConnection.userName);
        f->setProperty("reason", "That name is already connected");
        sendEvent("renamed", f);

        beginConnect();
        return;
    }

    pendingJoin = false;
    pendingWatchPublic = false;
}

void ControlServer::beginConnect()
{
    if (processor.isConnectedToServer())
        processor.disconnectFromServer();

    WeakReference<ControlServer> weak(this);
    Timer::callAfterDelay(100, [weak]() {
        auto * self = weak.get();
        if (self == nullptr) return;
        auto & info = self->pendingConnection;
        if (! self->processor.connectToServer(info.serverHost, info.serverPort, info.userName, info.userPassword)) {
            self->pendingJoin = false;
            self->pendingWatchPublic = false;
            DynamicObject::Ptr f = new DynamicObject();
            f->setProperty("ok", false);
            f->setProperty("error", "Could not start connecting to " + info.serverHost + ":" + String(info.serverPort));
            self->sendEvent("connected", f);
        }
    });
}


//==============================================================================
// Commands

var ControlServer::cmdHelp()
{
    auto r = okReply();
    StringArray cmds { "help", "status", "connect", "disconnect", "leave", "peers", "set_peer",
        "set_mic", "set_monitor", "set_output", "set_default_buffer", "set_metronome",
        "chat", "chat_history", "record_start", "record_stop", "save_setup", "load_setup",
        "save_state", "audio", "set_audio", "levels", "watch_levels", "quit",
        "formats", "set_send", "reset_buffer", "set_recording", "set_options", "public_groups" };
    Array<var> list;
    for (auto & c : cmds) list.add(c);
    put(r, "commands", list);
    put(r, "doc", "doc/control-socket.md in the SonoBus source, or share/doc/sonobus/control-socket.md");
    return r;
}

var ControlServer::cmdStatus()
{
    auto r = okReply();
    put(r, "version", SONO_CONTROL_VERSION);
    put(r, "control_socket", socketPath);
    put(r, "connected", processor.isConnectedToServer());
    put(r, "connecting", pendingJoin);
    put(r, "group", processor.getCurrentJoinedGroup());
    put(r, "username", processor.getCurrentUsername());
    if (processor.isConnectedToServer() || pendingJoin) {
        put(r, "server", pendingConnection.serverHost.isNotEmpty()
                ? pendingConnection.serverHost + ":" + String(pendingConnection.serverPort) : String());
    }
    put(r, "connected_seconds", tidy(processor.getElapsedConnectedTime()));
    put(r, "peer_count", processor.getNumberRemotePeers());

    float micGain = processor.getInputGroupCount() > 0 ? processor.getInputGroupGain(0) : 1.0f;
    put(r, "mic_gain", tidy(micGain));
    put(r, "mic_gain_db", tidy(toDb(micGain), -100.0));
    put(r, "mic_muted", getParam(SonobusAudioProcessor::paramMainSendMute) > 0.5f);
    put(r, "input_muted", getParam(SonobusAudioProcessor::paramMainInMute) > 0.5f);
    float mon = getParam(SonobusAudioProcessor::paramDry);
    put(r, "monitor_level", tidy(mon));
    put(r, "monitor_on", mon > 0.0f);
    put(r, "output_level", tidy(getParam(SonobusAudioProcessor::paramWet)));
    put(r, "output_muted", getParam(SonobusAudioProcessor::paramMainRecvMute) > 0.5f);
    put(r, "default_buffer_ms", tidy(getParam(SonobusAudioProcessor::paramDefaultNetbufMs) * 1000.0));
    put(r, "default_buffer_mode", bufferModeName((SonobusAudioProcessor::AutoNetBufferMode) (int) getParam(SonobusAudioProcessor::paramDefaultAutoNetbuf)));
    put(r, "metronome_on", getParam(SonobusAudioProcessor::paramMetEnabled) > 0.5f);
    put(r, "metronome_tempo", tidy(getParam(SonobusAudioProcessor::paramMetTempo)));
    put(r, "metronome_level", tidy(getParam(SonobusAudioProcessor::paramMetGain)));
    put(r, "metronome_sent", getParam(SonobusAudioProcessor::paramSendMetAudio) > 0.5f);
    putSendInfo(r);
    putRecordingInfo(r);
    putOptions(r);

    bool rec = processor.isRecordingToFile();
    put(r, "recording", rec);
    if (rec) put(r, "record_seconds", tidy(processor.getElapsedRecordTime()));

    put(r, "sample_rate", tidy(processor.getSampleRate()));
    put(r, "block_size", processor.getBlockSize());
    if (hooks.deviceManager != nullptr) {
        if (auto * dev = hooks.deviceManager->getCurrentAudioDevice()) {
            put(r, "audio_type", dev->getTypeName());
            put(r, "audio_device", dev->getName());
        } else {
            put(r, "audio_device", "");
        }
    }
    return r;
}

var ControlServer::cmdConnect(const var & req)
{
    AooServerConnectionInfo info;
    info.serverHost = DEFAULT_SERVER_HOST;
    info.serverPort = DEFAULT_SERVER_PORT;

    auto server = req["server"].toString().trim();
    if (server.isNotEmpty()) {
        // "host", "host:port", or "[ipv6]:port"
        if (server.startsWith("[")) {
            info.serverHost = server.fromFirstOccurrenceOf("[", false, false).upToFirstOccurrenceOf("]", false, false);
            auto portPart = server.fromFirstOccurrenceOf("]:", false, false);
            if (portPart.getIntValue() > 0) info.serverPort = portPart.getIntValue();
        } else if (server.containsChar(':') && server.indexOfChar(':') == server.lastIndexOfChar(':')) {
            info.serverHost = server.upToFirstOccurrenceOf(":", false, false);
            auto portPart = server.fromFirstOccurrenceOf(":", false, false);
            if (portPart.getIntValue() > 0) info.serverPort = portPart.getIntValue();
        } else {
            info.serverHost = server;
        }
    }
    if (has(req, "port") && (int) req["port"] > 0)
        info.serverPort = (int) req["port"];

    info.groupName = req["group"].toString().trim();
    info.groupPassword = req["password"].toString();
    info.groupIsPublic = (bool) req["public"];
    info.userName = req["username"].toString().trim();
    if (info.userName.isEmpty()) info.userName = SystemStats::getFullUserName().trim();
    if (info.userName.isEmpty()) info.userName = SystemStats::getComputerName().trim();

    if (info.groupName.isEmpty()) return errorReply("A group name is needed (\"group\")");
    if (info.userName.isEmpty()) return errorReply("A name for yourself is needed (\"username\")");
    if (info.serverHost.isEmpty() || info.serverPort <= 0 || info.serverPort > 65535)
        return errorReply("The server address is not valid");

    pendingConnection = info;

    if (hooks.connectWithInfo) {
        hooks.connectWithInfo(info);
    } else {
        pendingJoin = true;
        renameAttempts = 0;
        beginConnect();
    }

    auto r = okReply();
    put(r, "pending", true);
    put(r, "server", info.serverHost + ":" + String(info.serverPort));
    put(r, "group", info.groupName);
    put(r, "username", info.userName);
    put(r, "note", "Watch for the events \"connected\" and \"group_joined\"");
    return r;
}

var ControlServer::cmdDisconnect()
{
    pendingJoin = false;
    bool was = processor.isConnectedToServer();
    processor.disconnectFromServer();
    auto r = okReply();
    put(r, "was_connected", was);
    return r;
}

var ControlServer::cmdLeave()
{
    auto group = processor.getCurrentJoinedGroup();
    if (group.isEmpty()) return errorReply("Not in a group");
    processor.leaveServerGroup(group);
    auto r = okReply();
    put(r, "group", group);
    return r;
}

var ControlServer::peerInfo(int i)
{
    auto p = makeObject();
    put(p, "index", i);
    put(p, "name", processor.getRemotePeerUserName(i));
    put(p, "connected", processor.getRemotePeerConnected(i));
    put(p, "receiving", processor.getRemotePeerRecvActive(i));
    put(p, "sending", processor.getRemotePeerSendActive(i));

    float gain = processor.getRemotePeerLevelGain(i);
    put(p, "gain", tidy(gain));
    put(p, "gain_db", tidy(toDb(gain), -100.0));
    // SonoBus applies a person's level twice on the way to the output (in the
    // channel group and again in the pan stage), so what is heard changes
    // twice as many dB as the setting. Its own window shows the setting.
    put(p, "heard_gain_db", tidy(2.0f * toDb(gain), -100.0));
    put(p, "muted", ! processor.getRemotePeerRecvAllow(i));
    put(p, "soloed", processor.getRemotePeerSoloed(i));
    put(p, "safety_muted", processor.getRemotePeerSafetyMuted(i));
    put(p, "blocked_us", processor.getRemotePeerBlockedUs(i));
    put(p, "recording", processor.isRemotePeerRecording(i));
    put(p, "channels", processor.getRemotePeerRecvChannelCount(i));

    put(p, "buffer_ms", tidy(processor.getRemotePeerBufferTime(i)));
    bool initDone = false;
    put(p, "buffer_mode", bufferModeName(processor.getRemotePeerAutoresizeBufferMode(i, initDone)));

    SonobusAudioProcessor::LatencyInfo lat;
    if (processor.getRemotePeerLatencyInfo(i, lat)) {
        put(p, "latency_ms", tidy(lat.totalRoundtripMs));
        put(p, "ping_ms", tidy(lat.pingMs));
        put(p, "jitter_ms", tidy(lat.jitterMs));
        put(p, "latency_estimated", lat.estimated || ! lat.isreal);
    }

    put(p, "level_db", tidy(meterDb(processor.getRemotePeerRecvMeterSource(i)), -100.0));

    auto received = (int64) processor.getRemotePeerPacketsReceived(i);
    auto dropped = (int64) processor.getRemotePeerPacketsDropped(i);
    put(p, "packets_received", received);
    put(p, "packets_dropped", dropped);
    put(p, "packets_sent", (int64) processor.getRemotePeerPacketsSent(i));
    put(p, "packets_resent", (int64) processor.getRemotePeerPacketsResent(i));
    // the share of packets lost since the counts were last reset
    auto found = receivedAtReset.find(processor.getRemotePeerUserName(i));
    auto since = received - (found != receivedAtReset.end() && found->second <= received ? found->second : 0);
    put(p, "packets_received_since_reset", since);
    put(p, "packet_loss_percent", since + dropped > 0 ? tidy(100.0 * (double) dropped / (double) (since + dropped)) : 0.0);

    put(p, "pan", tidy(getPeerPan(i)));
    // what we send them, and what we asked them to send us
    int sendFormat = processor.getRemotePeerAudioCodecFormat(i);
    put(p, "send_quality", sendFormat);
    put(p, "send_quality_name", processor.getAudioCodeFormatName(sendFormat));
    int asked = processor.getRequestRemotePeerSendAudioCodecFormat(i);
    put(p, "receive_quality", asked);
    put(p, "receive_quality_name", asked >= 0 ? processor.getAudioCodeFormatName(asked) : String("No preference"));
    // what really arrives from them
    SonobusAudioProcessor::AudioCodecFormatInfo incoming;
    if (processor.getRemotePeerReceiveAudioCodecFormat(i, incoming))
        put(p, "incoming_quality", incoming.name);
    put(p, "sending_allowed", processor.getRemotePeerSendAllow(i));
    put(p, "send_channels", processor.getRemotePeerActualSendChannelCount(i));
    return p;
}

var ControlServer::cmdPeers()
{
    Array<var> list;
    for (int i = 0; i < processor.getNumberRemotePeers(); ++i)
        list.add(peerInfo(i));
    auto r = okReply();
    put(r, "group", processor.getCurrentJoinedGroup());
    put(r, "peers", list);
    return r;
}

var ControlServer::cmdSetPeer(const var & req)
{
    String error;
    int i = resolvePeer(req["peer"], error);
    if (i < 0) return errorReply(error);

    // check everything first, so that a mistake changes nothing
    float gain = 1.0f;
    bool hasGain = readGain(req, gain, 2.0f, error);
    if (! hasGain && error.isNotEmpty()) return errorReply(error);

    SonobusAudioProcessor::AutoNetBufferMode mode = SonobusAudioProcessor::AutoNetBufferModeAutoFull;
    if (has(req, "buffer_mode") && ! parseBufferMode(req["buffer_mode"].toString(), mode))
        return errorReply("buffer_mode must be manual, auto-increase, auto or initial-auto");
    double ms = 0.0;
    if (has(req, "buffer_ms")) {
        ms = (double) req["buffer_ms"];
        if (ms < 0.0 || ms > 5000.0) return errorReply("buffer_ms must be between 0 and 5000");
    }
    double pan = 0.0;
    if (has(req, "pan")) {
        pan = (double) req["pan"];
        if (! (pan >= -1.0 && pan <= 1.0)) return errorReply("pan must be between -1 (left) and 1 (right)");
    }
    int sendFormat = -1;
    if (has(req, "send_quality")) {
        sendFormat = resolveFormat(req["send_quality"], false, error);
        if (sendFormat < 0) return errorReply(error);
    }
    int askFormat = -1;
    if (has(req, "receive_quality")) {
        askFormat = resolveFormat(req["receive_quality"], true, error);
        if (askFormat < -1) return errorReply(error);
    }

    if (hasGain)
        processor.setRemotePeerLevelGain(i, gain);
    if (has(req, "muted")) {
        if ((bool) req["muted"])
            processor.setRemotePeerRecvAllow(i, false);   // the window's MUTE button
        else
            processor.setRemotePeerRecvActive(i, true);   // allow and ask for audio again
    }
    if (has(req, "solo"))
        processor.setRemotePeerSoloed(i, (bool) req["solo"]);
    if (has(req, "buffer_mode"))
        processor.setRemotePeerAutoresizeBufferMode(i, mode);
    if (has(req, "buffer_ms"))
        processor.setRemotePeerBufferTime(i, (float) ms);
    if ((bool) req["reset_buffer"])
        processor.setRemotePeerBufferTime(i, 0.0f);       // "Reset Jitter Buffer": to the smallest
    if ((bool) req["reset_stats"]) {
        processor.resetRemotePeerPacketStats(i);          // "Reset Dropped"
        receivedAtReset[processor.getRemotePeerUserName(i)] = (int64) processor.getRemotePeerPacketsReceived(i);
    }
    if (has(req, "pan"))
        setPeerPan(i, (float) pan);
    if (has(req, "send_quality"))
        processor.setRemotePeerAudioCodecFormat(i, sendFormat);
    if (has(req, "receive_quality")
        && ! processor.setRequestRemotePeerSendAudioCodecFormat(i, askFormat))
        return errorReply("The quality could not be asked of " + processor.getRemotePeerUserName(i));
    if (has(req, "sending")) {
        if ((bool) req["sending"])
            processor.setRemotePeerSendActive(i, true);   // allow, and start sending
        else
            processor.setRemotePeerSendAllow(i, false);   // the window's "Disable Sending"
    }

    auto r = okReply();
    put(r, "peer", peerInfo(i));
    return r;
}

var ControlServer::cmdSetMic(const var & req)
{
    String error;
    float gain;
    if (readGain(req, gain, 4.0f, error)) {
        for (int g = 0; g < jmax(1, processor.getInputGroupCount()); ++g)
            processor.setInputGroupGain(g, gain);
    } else if (error.isNotEmpty()) {
        return errorReply(error);
    }

    // "muted": the others do not hear you (the window's main microphone button)
    if (has(req, "muted"))
        setParam(SonobusAudioProcessor::paramMainSendMute, (bool) req["muted"] ? 1.0f : 0.0f);
    // "input_muted": your input is silenced completely, also for yourself and recordings
    if (has(req, "input_muted"))
        setParam(SonobusAudioProcessor::paramMainInMute, (bool) req["input_muted"] ? 1.0f : 0.0f);

    auto r = okReply();
    float g = processor.getInputGroupCount() > 0 ? processor.getInputGroupGain(0) : 1.0f;
    put(r, "mic_gain", tidy(g));
    put(r, "mic_gain_db", tidy(toDb(g), -100.0));
    put(r, "mic_muted", getParam(SonobusAudioProcessor::paramMainSendMute) > 0.5f);
    put(r, "input_muted", getParam(SonobusAudioProcessor::paramMainInMute) > 0.5f);
    return r;
}

var ControlServer::cmdSetMonitor(const var & req)
{
    float level = getParam(SonobusAudioProcessor::paramDry);

    if (has(req, "level")) {
        level = (float) (double) req["level"];
        if (level < 0.0f || level > 1.0f) return errorReply("level must be between 0 and 1");
    }
    if (has(req, "on")) {
        if ((bool) req["on"]) {
            if (level <= 0.0f) level = monitorLevelBeforeOff > 0.0f ? monitorLevelBeforeOff : 1.0f;
        } else {
            if (level > 0.0f) monitorLevelBeforeOff = level;
            level = 0.0f;
        }
    }
    setParam(SonobusAudioProcessor::paramDry, level);

    auto r = okReply();
    put(r, "monitor_level", tidy(getParam(SonobusAudioProcessor::paramDry)));
    put(r, "monitor_on", getParam(SonobusAudioProcessor::paramDry) > 0.0f);
    return r;
}

var ControlServer::cmdSetOutput(const var & req)
{
    if (has(req, "level")) {
        float level = (float) (double) req["level"];
        if (level < 0.0f || level > 2.0f) return errorReply("level must be between 0 and 2");
        setParam(SonobusAudioProcessor::paramWet, level);
    }
    if (has(req, "muted"))
        setParam(SonobusAudioProcessor::paramMainRecvMute, (bool) req["muted"] ? 1.0f : 0.0f);

    auto r = okReply();
    put(r, "output_level", tidy(getParam(SonobusAudioProcessor::paramWet)));
    put(r, "output_muted", getParam(SonobusAudioProcessor::paramMainRecvMute) > 0.5f);
    return r;
}

var ControlServer::cmdSetDefaultBuffer(const var & req)
{
    if (has(req, "mode")) {
        SonobusAudioProcessor::AutoNetBufferMode mode;
        if (! parseBufferMode(req["mode"].toString(), mode))
            return errorReply("mode must be manual, auto-increase, auto or initial-auto");
        setParam(SonobusAudioProcessor::paramDefaultAutoNetbuf, (float) (int) mode);
    }
    if (has(req, "ms")) {
        double ms = (double) req["ms"];
        if (ms < 0.0 || ms > 1000.0) return errorReply("ms must be between 0 and 1000");
        setParam(SonobusAudioProcessor::paramDefaultNetbufMs, (float) (ms / 1000.0));
    }

    // "all": also apply to everyone already in the group
    if ((bool) req["all"]) {
        auto mode = (SonobusAudioProcessor::AutoNetBufferMode) (int) getParam(SonobusAudioProcessor::paramDefaultAutoNetbuf);
        float ms = getParam(SonobusAudioProcessor::paramDefaultNetbufMs) * 1000.0f;
        for (int i = 0; i < processor.getNumberRemotePeers(); ++i) {
            processor.setRemotePeerAutoresizeBufferMode(i, mode);
            if (has(req, "ms")) processor.setRemotePeerBufferTime(i, ms);
        }
    }

    auto r = okReply();
    put(r, "default_buffer_ms", tidy(getParam(SonobusAudioProcessor::paramDefaultNetbufMs) * 1000.0));
    put(r, "default_buffer_mode", bufferModeName((SonobusAudioProcessor::AutoNetBufferMode) (int) getParam(SonobusAudioProcessor::paramDefaultAutoNetbuf)));
    return r;
}

var ControlServer::cmdSetMetronome(const var & req)
{
    if (has(req, "on"))
        setParam(SonobusAudioProcessor::paramMetEnabled, (bool) req["on"] ? 1.0f : 0.0f);
    if (has(req, "tempo")) {
        double t = (double) req["tempo"];
        if (t < 10.0 || t > 400.0) return errorReply("tempo must be between 10 and 400");
        setParam(SonobusAudioProcessor::paramMetTempo, (float) t);
    }
    if (has(req, "level")) {
        double l = (double) req["level"];
        if (l < 0.0 || l > 1.0) return errorReply("level must be between 0 and 1");
        setParam(SonobusAudioProcessor::paramMetGain, (float) l);
    }
    if (has(req, "send"))
        setParam(SonobusAudioProcessor::paramSendMetAudio, (bool) req["send"] ? 1.0f : 0.0f);

    auto r = okReply();
    put(r, "metronome_on", getParam(SonobusAudioProcessor::paramMetEnabled) > 0.5f);
    put(r, "metronome_tempo", tidy(getParam(SonobusAudioProcessor::paramMetTempo)));
    put(r, "metronome_level", tidy(getParam(SonobusAudioProcessor::paramMetGain)));
    put(r, "metronome_sent", getParam(SonobusAudioProcessor::paramSendMetAudio) > 0.5f);
    return r;
}

var ControlServer::cmdChat(const var & req)
{
    auto text = req["text"].toString();
    if (text.trim().isEmpty()) return errorReply("Nothing to send (\"text\")");
    if (processor.getCurrentJoinedGroup().isEmpty()) return errorReply("Not in a group");

    SBChatEvent event;
    event.type = SBChatEvent::UserType;
    event.from = processor.getCurrentUsername();
    event.group = processor.getCurrentJoinedGroup();
    event.message = text;
    event.targets = req["to"].toString().trim(); // empty: everyone

    if (! processor.sendChatEvent(event)) return errorReply("The message could not be sent");

    event.type = SBChatEvent::SelfType;
    addChatToHistory(event);
    return okReply();
}

var ControlServer::cmdChatHistory(const var & req)
{
    int count = has(req, "count") ? jmax(1, (int) req["count"]) : 50;
    Array<var> list;
    {
        const ScopedLock sl(chatLock);
        int start = jmax(0, chatHistory.size() - count);
        for (int i = start; i < chatHistory.size(); ++i)
            list.add(chatToVar(chatHistory.getReference(i)));
    }
    auto r = okReply();
    put(r, "messages", list);
    return r;
}

var ControlServer::cmdRecordStart(const var & req)
{
    if (processor.isRecordingToFile()) return errorReply("Already recording");

    File folder;
    auto folderArg = req["folder"].toString().trim();
    if (folderArg.isNotEmpty()) {
        folder = File::getCurrentWorkingDirectory().getChildFile(folderArg);
    } else {
        auto url = processor.getDefaultRecordingDirectory();
        if (url.isLocalFile()) folder = url.getLocalFile();
    }
    if (folder == File()) return errorReply("Say where to record (\"folder\")");
    if (! folder.isDirectory() && ! folder.createDirectory())
        return errorReply("Could not create the folder " + folder.getFullPathName());

    // what to record: "mix", "self", "mix-minus-self", "individual"; or a list
    // (default: the choice made with set_recording, normally the mix)
    uint32 options = 0;
    String whatError;
    if (! parseRecordWhat(req["what"], options, whatError)) return errorReply(whatError);

    auto format = SonobusAudioProcessor::FileFormatDefault;
    String ext = ".flac";
    auto fmt = req["format"].toString().trim().toLowerCase();
    if (fmt == "flac") { format = SonobusAudioProcessor::FileFormatFLAC; ext = ".flac"; }
    else if (fmt == "wav") { format = SonobusAudioProcessor::FileFormatWAV; ext = ".wav"; }
    else if (fmt == "ogg") { format = SonobusAudioProcessor::FileFormatOGG; ext = ".ogg"; }
    else if (fmt.isNotEmpty()) return errorReply("format must be flac, wav or ogg");

    auto name = req["name"].toString().trim();
    if (name.isEmpty()) {
        auto group = processor.getCurrentJoinedGroup();
        name = (group.isEmpty() ? String("SonoBusSession") : group) + "_" + Time::getCurrentTime().formatted("%Y-%m-%d_%H.%M.%S");
    }
    name = File::createLegalFileName(name) + ext;

    URL mainUrl;
    if (! processor.startRecordingToFile(URL(folder), name, mainUrl, options, format))
        return errorReply("Recording did not start: " + processor.getLastErrorMessage());

    auto r = okReply();
    auto path = mainUrl.isLocalFile() ? mainUrl.getLocalFile().getFullPathName() : mainUrl.toString(false);
    put(r, "file", path);
    put(r, "folder", folder.getFullPathName());

    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("file", path);
    sendEvent("recording_started", f);
    return r;
}

var ControlServer::cmdRecordStop()
{
    if (! processor.isRecordingToFile()) return errorReply("Not recording");
    double seconds = processor.getElapsedRecordTime();
    processor.stopRecordingToFile();
    auto r = okReply();
    put(r, "seconds", tidy(seconds));

    DynamicObject::Ptr f = new DynamicObject();
    f->setProperty("seconds", tidy(seconds));
    sendEvent("recording_stopped", f);
    return r;
}

var ControlServer::cmdSaveSetup(const var & req)
{
    auto fileArg = req["file"].toString().trim();
    if (fileArg.isEmpty()) return errorReply("Say where to save (\"file\")");
    File file = File::getCurrentWorkingDirectory().getChildFile(fileArg);

    // the same contents as "Save Setup" in the SonoBus window
    MemoryBlock data;
    processor.getStateInformationWithOptions(data, false, true, true);

    PropertiesFile::Options opts;
    PropertiesFile propfile(file, opts);

    if (hooks.deviceManager != nullptr) {
        std::unique_ptr<XmlElement> xml(hooks.deviceManager->createStateXml());
        propfile.setValue("audioSetup", xml.get());
    }
    std::unique_ptr<XmlElement> filtxml = juce::parseXML(String::createStringFromData(data.getData(), (int) data.getSize()));
    if (filtxml) propfile.setValue("filterStateXML", filtxml.get());

    if (! propfile.save()) return errorReply("Could not write " + file.getFullPathName());

    auto r = okReply();
    put(r, "file", file.getFullPathName());
    return r;
}

var ControlServer::cmdLoadSetup(const var & req)
{
    if (! hooks.loadSetup) return errorReply("Loading a setup is not available here");
    auto fileArg = req["file"].toString().trim();
    if (fileArg.isEmpty()) return errorReply("Say which file (\"file\")");
    File file = File::getCurrentWorkingDirectory().getChildFile(fileArg);
    if (! file.existsAsFile()) return errorReply("No such file: " + file.getFullPathName());
    if (! hooks.loadSetup(file)) return errorReply("Could not load " + file.getFullPathName());
    auto r = okReply();
    put(r, "file", file.getFullPathName());
    return r;
}

var ControlServer::cmdSaveState()
{
    if (! hooks.saveState) return errorReply("Saving is not available here");
    processor.commitAllPeerCaches();
    hooks.saveState();
    return okReply();
}

var ControlServer::cmdAudio()
{
    auto * dm = hooks.deviceManager;
    if (dm == nullptr) return errorReply("No audio device manager");

    auto r = okReply();
    auto setup = dm->getAudioDeviceSetup();
    put(r, "type", dm->getCurrentAudioDeviceType());
    put(r, "input", setup.inputDeviceName);
    put(r, "output", setup.outputDeviceName);
    if (auto * dev = dm->getCurrentAudioDevice()) {
        put(r, "running", dev->isPlaying());
        put(r, "sample_rate", tidy(dev->getCurrentSampleRate()));
        put(r, "buffer_size", dev->getCurrentBufferSizeSamples());
        put(r, "input_channels", dev->getActiveInputChannels().countNumberOfSetBits());
        put(r, "output_channels", dev->getActiveOutputChannels().countNumberOfSetBits());
        put(r, "input_latency", dev->getInputLatencyInSamples());
        put(r, "output_latency", dev->getOutputLatencyInSamples());
        Array<var> sizes, rates;
        for (auto n : dev->getAvailableBufferSizes()) sizes.add(n);
        for (auto n : dev->getAvailableSampleRates()) rates.add(tidy(n));
        put(r, "buffer_sizes", sizes);
        put(r, "sample_rates", rates);
    } else {
        put(r, "running", false);
    }

    Array<var> types;
    for (auto * t : dm->getAvailableDeviceTypes()) {
        t->scanForDevices();
        auto tv = makeObject();
        put(tv, "type", t->getTypeName());
        Array<var> ins, outs;
        for (auto & n : t->getDeviceNames(true)) ins.add(n);
        for (auto & n : t->getDeviceNames(false)) outs.add(n);
        put(tv, "inputs", ins);
        put(tv, "outputs", outs);
        types.add(tv);
    }
    put(r, "types", types);
    return r;
}

var ControlServer::cmdSetAudio(const var & req)
{
    auto * dm = hooks.deviceManager;
    if (dm == nullptr) return errorReply("No audio device manager");

    auto type = req["type"].toString().trim();
    if (type.isNotEmpty() && type != dm->getCurrentAudioDeviceType()) {
        bool known = false;
        for (auto * t : dm->getAvailableDeviceTypes())
            if (t->getTypeName() == type) known = true;
        if (! known) return errorReply("Unknown audio system: " + type);
        dm->setCurrentAudioDeviceType(type, true);
    }

    auto setup = dm->getAudioDeviceSetup();
    if (has(req, "input")) { setup.inputDeviceName = req["input"].toString(); setup.useDefaultInputChannels = true; }
    if (has(req, "output")) { setup.outputDeviceName = req["output"].toString(); setup.useDefaultOutputChannels = true; }
    if (has(req, "sample_rate")) setup.sampleRate = (double) req["sample_rate"];
    if (has(req, "buffer_size")) setup.bufferSize = (int) req["buffer_size"];

    auto err = dm->setAudioDeviceSetup(setup, true);
    if (err.isNotEmpty()) return errorReply(err);

    if (hooks.saveState) hooks.saveState();
    return cmdAudio();
}

var ControlServer::levelsSnapshot()
{
    auto r = makeObject();
    put(r, "input_db", tidy(meterDb(&processor.getInputMeterSource()), -100.0));
    put(r, "send_db", tidy(meterDb(&processor.getSendMeterSource()), -100.0));
    put(r, "output_db", tidy(meterDb(&processor.getOutputMeterSource()), -100.0));
    Array<var> peers;
    for (int i = 0; i < processor.getNumberRemotePeers(); ++i) {
        auto p = makeObject();
        put(p, "index", i);
        put(p, "name", processor.getRemotePeerUserName(i));
        put(p, "level_db", tidy(meterDb(processor.getRemotePeerRecvMeterSource(i)), -100.0));
        peers.add(p);
    }
    put(r, "peers", peers);
    return r;
}

var ControlServer::cmdWatchLevels(int clientId, const var & req)
{
    int interval = has(req, "interval_ms") ? (int) req["interval_ms"] : 500;
    if (interval != 0) interval = jlimit(100, 60000, interval);
    {
        const ScopedLock sl(clientsLock);
        auto it = clients.find(clientId);
        if (it != clients.end()) {
            it->second.levelsIntervalMs = interval;
            it->second.lastLevelsStamp = 0;
        }
    }
    auto r = okReply();
    put(r, "interval_ms", interval);
    return r;
}

var ControlServer::cmdQuit()
{
    // answer first, then quit a moment later so the answer gets out
    Timer::callAfterDelay(300, [quit = hooks.quit]() {
        if (quit) quit();
        else if (auto * app = JUCEApplicationBase::getInstance()) app->systemRequestedQuit();
    });
    return okReply();
}


//==============================================================================
// Sending quality, pan, recording choices, options and public groups

var ControlServer::formatInfo(int index) const
{
    auto v = makeObject();
    put(v, "index", index);
    SonobusAudioProcessor::AudioCodecFormatInfo info;
    if (! processor.getAudioCodeFormatInfo(index, info)) return v;
    put(v, "name", info.name);
    if (info.codec == SonobusAudioProcessor::CodecOpus) {
        put(v, "codec", "opus");
        put(v, "kbps", info.bitrate / 1000);
        // SonoBus's own window marks these "not recommended": more delay
        put(v, "recommended", info.bitrate >= 96000);
    } else {
        put(v, "codec", "pcm");
        put(v, "bits", info.bitdepth * 8);
        put(v, "float", info.bitdepth >= 4);
        put(v, "recommended", true);
    }
    return v;
}

int ControlServer::resolveFormat(const var & which, bool allowNone, String & error) const
{
    const int count = processor.getNumberAudioCodecFormats();

    if (which.isInt() || which.isInt64() || which.isDouble()) {
        int index = (int) which;
        if (index == -1 && allowNone) return -1;
        if (index >= 0 && index < count) return index;
        error = "No quality number " + String(index) + " (0 to " + String(count - 1) + ", see \"formats\")";
        return -2;
    }

    auto want = squash(which.toString());
    if (allowNone && (want.isEmpty() || want == "none" || want == "nopreference" || want == "any"))
        return -1;

    SonobusAudioProcessor::AudioCodecFormatInfo info;
    for (int i = 0; i < count; ++i)
        if (processor.getAudioCodeFormatInfo(i, info) && squash(info.name) == want) return i;

    // short forms: "pcm16", "pcm 24", "24 bit", "opus96", "96", "96 kbps"
    for (int i = 0; i < count; ++i) {
        if (! processor.getAudioCodeFormatInfo(i, info)) continue;
        if (info.codec == SonobusAudioProcessor::CodecOpus) {
            String kb(info.bitrate / 1000);
            if (want == kb || want == "opus" + kb || want == kb + "kbps" || want == "opus" + kb + "kbps"
                || want == kb + "kbpsch" || want == "opus" + kb + "kbpsch")
                return i;
        } else {
            String bits(info.bitdepth * 8);
            if (want == "pcm" + bits || want == "pcm" + bits + "bit" || want == bits + "bit"
                || want == "pcm" + bits + "float" || want == bits + "bitfloat")
                return i;
        }
    }
    error = "Unknown quality: \"" + which.toString() + "\" (see \"formats\")";
    return -2;
}

// One pan for a person, from -1 (left) through 0 (as they send it) to 1
// (right). Someone sending in stereo keeps both sides at 0; moving right
// brings the left side over, until both are on the right.
float ControlServer::getPeerPan(int index) const
{
    int start = 0, count = 0;
    if (! processor.getRemotePeerChannelGroupStartAndCount(index, 0, start, count))
        return 0.0f;
    if (count == 2) {
        float l = processor.getRemotePeerChannelPan(index, 0, 0);
        float r = processor.getRemotePeerChannelPan(index, 0, 1);
        if (l > -0.999f && r >= 0.999f) return (l + 1.0f) * 0.5f;
        if (r < 0.999f && l <= -0.999f) return (r - 1.0f) * 0.5f;
        return (l + r) * 0.5f;
    }
    return processor.getRemotePeerChannelPan(index, 0, 0);
}

void ControlServer::setPeerPan(int index, float pan)
{
    pan = jlimit(-1.0f, 1.0f, pan);
    const int groups = jmax(1, processor.getRemotePeerChannelGroupCount(index));
    // both the mono and the stereo pan, so it holds when they change between them
    for (int g = 0; g < groups; ++g)
        processor.setRemotePeerChannelGroupPans(index, g, pan,
                                                pan <= 0.0f ? -1.0f : -1.0f + 2.0f * pan,
                                                pan >= 0.0f ? 1.0f : 1.0f + 2.0f * pan);
}

void ControlServer::putSendInfo(var & r)
{
    int def = processor.getDefaultAudioCodecFormat();
    put(r, "send_quality", def);
    put(r, "send_quality_name", processor.getAudioCodeFormatName(def));
    put(r, "send_channels", sendChannelsName((int) getParam(SonobusAudioProcessor::paramSendChannels)));
    put(r, "send_channels_count", processor.getActiveSendChannelCount());
}

void ControlServer::putRecordingInfo(var & r)
{
    put(r, "record_format", recordFormatName(processor.getDefaultRecordingFormat()));
    put(r, "record_bits", processor.getDefaultRecordingBitsPerSample());
    put(r, "record_what", recordWhatList(processor.getDefaultRecordingOptions()));
    auto dir = processor.getDefaultRecordingDirectory();
    put(r, "record_folder", dir.isLocalFile() ? dir.getLocalFile().getFullPathName() : dir.toString(false));
}

void ControlServer::putOptions(var & r)
{
    put(r, "default_peer_level", tidy(getParam(SonobusAudioProcessor::paramDefaultPeerLevel)));
    put(r, "udp_port", processor.getUseSpecificUdpPort());
    put(r, "udp_local_port", processor.getUdpLocalPort());
}

var ControlServer::cmdFormats()
{
    Array<var> list;
    for (int i = 0; i < processor.getNumberAudioCodecFormats(); ++i)
        list.add(formatInfo(i));
    auto r = okReply();
    put(r, "formats", list);
    put(r, "default", processor.getDefaultAudioCodecFormat());
    return r;
}

var ControlServer::cmdSetSend(const var & req)
{
    String error;
    int format = -1;
    if (has(req, "quality")) {
        format = resolveFormat(req["quality"], false, error);
        if (format < 0) return errorReply(error);
    }
    int channels = 0;
    if (has(req, "channels") && ! parseSendChannels(req["channels"], channels))
        return errorReply("channels must be mono, stereo or match (as many as your inputs)");

    if (has(req, "quality")) {
        // the quality for people who join from now on, and (unless "all" is
        // false) for everyone already in the group, like "Change for all"
        processor.setDefaultAudioCodecFormat(format);
        if (! has(req, "all") || (bool) req["all"])
            for (int i = 0; i < processor.getNumberRemotePeers(); ++i)
                processor.setRemotePeerAudioCodecFormat(i, format);
    }
    if (has(req, "channels"))
        setParam(SonobusAudioProcessor::paramSendChannels, (float) channels);
    if (has(req, "muted"))
        setParam(SonobusAudioProcessor::paramMainSendMute, (bool) req["muted"] ? 1.0f : 0.0f);

    auto r = okReply();
    putSendInfo(r);
    put(r, "mic_muted", getParam(SonobusAudioProcessor::paramMainSendMute) > 0.5f);
    return r;
}

var ControlServer::cmdResetBuffer(const var & req)
{
    auto r = okReply();
    if (has(req, "peer")) {
        String error;
        int i = resolvePeer(req["peer"], error);
        if (i < 0) return errorReply(error);
        processor.setRemotePeerBufferTime(i, 0.0f);
        put(r, "reset", 1);
        put(r, "peer", peerInfo(i));
        return r;
    }
    // everyone on an automatic buffer, as "Reset All Jitter Buffers" does
    int n = 0;
    bool initCompleted = false;
    for (int i = 0; i < processor.getNumberRemotePeers(); ++i) {
        if (processor.getRemotePeerAutoresizeBufferMode(i, initCompleted) != SonobusAudioProcessor::AutoNetBufferModeOff) {
            processor.setRemotePeerBufferTime(i, 0.0f);
            ++n;
        }
    }
    put(r, "reset", n);
    return r;
}

var ControlServer::cmdSetRecording(const var & req)
{
    String error;
    auto format = processor.getDefaultRecordingFormat();
    if (has(req, "format")) {
        auto f = req["format"].toString().trim().toLowerCase();
        if (f == "flac") format = SonobusAudioProcessor::FileFormatFLAC;
        else if (f == "wav") format = SonobusAudioProcessor::FileFormatWAV;
        else if (f == "ogg") format = SonobusAudioProcessor::FileFormatOGG;
        else return errorReply("format must be flac, wav or ogg");
    }
    int bits = processor.getDefaultRecordingBitsPerSample();
    if (has(req, "bits")) {
        bits = (int) req["bits"];
        if (bits != 16 && bits != 24) return errorReply("bits must be 16 or 24");
    }
    uint32 options = processor.getDefaultRecordingOptions();
    if (has(req, "what")) {
        if (! parseRecordWhat(req["what"], options, error)) return errorReply(error);
        if (options == 0) return errorReply("Say at least one thing to record (\"what\")");
    }
    File folder;
    if (has(req, "folder")) {
        auto f = req["folder"].toString().trim();
        if (f.isEmpty()) return errorReply("Say which folder (\"folder\")");
        folder = File::getCurrentWorkingDirectory().getChildFile(f);
        if (! folder.isDirectory() && ! folder.createDirectory())
            return errorReply("Could not create the folder " + folder.getFullPathName());
    }

    processor.setDefaultRecordingFormat(format);
    processor.setDefaultRecordingBitsPerSample(bits);
    processor.setDefaultRecordingOptions(options);
    if (folder != File()) processor.setDefaultRecordingDirectory(URL(folder));

    auto r = okReply();
    putRecordingInfo(r);
    return r;
}

var ControlServer::cmdSetOptions(const var & req)
{
    double level = 0.0;
    if (has(req, "default_peer_level")) {
        level = (double) req["default_peer_level"];
        if (! (level >= 0.0 && level <= 1.0)) return errorReply("default_peer_level must be between 0 and 1");
    }
    int port = 0;
    if (has(req, "udp_port")) {
        port = (int) req["udp_port"];
        if (port != 0 && (port < 1024 || port > 65535))
            return errorReply("udp_port must be 0 (any) or between 1024 and 65535");
    }

    if (has(req, "default_peer_level"))
        setParam(SonobusAudioProcessor::paramDefaultPeerLevel, (float) level);
    if (has(req, "udp_port"))
        processor.setUseSpecificUdpPort(port);

    auto r = okReply();
    putOptions(r);
    return r;
}

var ControlServer::publicGroupList()
{
    Array<AooPublicGroupInfo> infos;
    processor.getPublicGroupInfos(infos);
    Array<var> list;
    for (auto & g : infos) {
        auto v = makeObject();
        put(v, "group", g.groupName);
        put(v, "count", g.activeCount);
        list.add(v);
    }
    return list;
}

var ControlServer::cmdPublicGroups(const var & req)
{
    bool watch = has(req, "watch") ? (bool) req["watch"] : true;
    auto r = okReply();

    if (! watch) {
        processor.setWatchPublicGroups(false);
        put(r, "watching", false);
        return r;
    }

    if (processor.isConnectedToServer()) {
        // (asking again would empty the list until the server sends it anew)
        if (! processor.getWatchPublicGroups())
            processor.setWatchPublicGroups(true);
        put(r, "connected", true);
    } else {
        // connect to the server to see its public groups, without joining one
        String error;
        auto server = req["server"].toString().trim();
        AooServerConnectionInfo info;
        info.serverHost = DEFAULT_SERVER_HOST;
        info.serverPort = DEFAULT_SERVER_PORT;
        if (server.isNotEmpty()) {
            if (server.containsChar(':') && server.indexOfChar(':') == server.lastIndexOfChar(':')) {
                info.serverHost = server.upToFirstOccurrenceOf(":", false, false);
                if (server.fromFirstOccurrenceOf(":", false, false).getIntValue() > 0)
                    info.serverPort = server.fromFirstOccurrenceOf(":", false, false).getIntValue();
            } else {
                info.serverHost = server;
            }
        }
        info.userName = req["username"].toString().trim();
        if (info.userName.isEmpty()) info.userName = SystemStats::getFullUserName().trim();
        if (info.userName.isEmpty()) info.userName = SystemStats::getComputerName().trim();
        if (info.userName.isEmpty()) return errorReply("A name for yourself is needed (\"username\")");

        pendingConnection = info;
        pendingJoin = false;
        pendingWatchPublic = true;
        renameAttempts = 0;
        beginConnect();
        put(r, "connected", false);
        put(r, "pending", true);
        put(r, "note", "Watch for the event \"connected\", then \"public_group\" events; ask again for the list");
    }
    put(r, "watching", true);
    put(r, "groups", publicGroupList());
    return r;
}
