/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-9-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/

namespace juce::PipeWireClasses
{

/*  A native client of the PipeWire graph.

    The app shows up as one node, with a port for each channel in use. Each port is linked to one
    channel of the chosen device, and the devices stay shared with every other app.

    The buffer size is a request (node.latency). PipeWire runs the whole graph at the smallest size
    that any client asks for, so blocks may be shorter than the selected size, which is reported as
    the maximum. The exception is a card on a pro-audio profile, which fixes the size when it is
    opened. There the size is forced (node.force-quantum), so that PipeWire reopens the card with it.
    If the graph starts running larger blocks, or changes sample rate, the device restarts its
    callback with the real values.
*/

static constexpr auto pipeWireTypeName = "PipeWire";

// An upper bound on one graph cycle. PipeWire's own default limit is 8192.
static constexpr int maxCycleFrames = 16384;

static constexpr uint32 connectTimeoutMs = 2000;

// It takes a moment to wake up a suspended device, and a Bluetooth one takes the longest.
static constexpr uint32 openTimeoutMs = 4000;

static String getClientName()
{
   #ifdef JucePlugin_Name
    return JucePlugin_Name;
   #else
    if (auto* app = JUCEApplicationBase::getInstance())
        return app->getApplicationName();

    return File::getSpecialLocation (File::currentExecutableFile).getFileNameWithoutExtension();
   #endif
}

//==============================================================================
// The functions that are resolved at runtime. Everything else that is used from the PipeWire headers
// (pw_core_*, pw_registry_*, pw_metadata_*, spa_*) is inline.
#define JUCE_PIPEWIRE_FUNCTIONS(X) \
    X (pw_init) \
    X (pw_get_library_version) \
    X (pw_properties_new_dict) \
    X (pw_properties_free) \
    X (pw_thread_loop_new) \
    X (pw_thread_loop_destroy) \
    X (pw_thread_loop_start) \
    X (pw_thread_loop_stop) \
    X (pw_thread_loop_lock) \
    X (pw_thread_loop_unlock) \
    X (pw_thread_loop_get_loop) \
    X (pw_context_new) \
    X (pw_context_destroy) \
    X (pw_context_connect) \
    X (pw_core_disconnect) \
    X (pw_proxy_add_listener) \
    X (pw_proxy_destroy) \
    X (pw_filter_new) \
    X (pw_filter_destroy) \
    X (pw_filter_add_listener) \
    X (pw_filter_add_port) \
    X (pw_filter_connect) \
    X (pw_filter_get_state) \
    X (pw_filter_get_node_id) \
    X (pw_filter_get_dsp_buffer)

struct Library
{
    #define JUCE_PIPEWIRE_DECLARE(name) decltype (&::name) name = nullptr;
    JUCE_PIPEWIRE_FUNCTIONS (JUCE_PIPEWIRE_DECLARE)
    #undef JUCE_PIPEWIRE_DECLARE

    /*  Returns nullptr if PipeWire isn't installed.

        The library is loaded once, and stays loaded until the process ends.
    */
    static const Library* get()
    {
        static const Library library;
        return library.loaded ? &library : nullptr;
    }

private:
    Library()
    {
        auto* const handle = dlopen ("libpipewire-0.3.so.0", RTLD_LAZY | RTLD_LOCAL);

        if (handle == nullptr)
            return;

        loaded = true;

        #define JUCE_PIPEWIRE_RESOLVE(name) \
            name = reinterpret_cast<decltype (name)> (dlsym (handle, #name)); \
            loaded = loaded && name != nullptr;
        JUCE_PIPEWIRE_FUNCTIONS (JUCE_PIPEWIRE_RESOLVE)
        #undef JUCE_PIPEWIRE_RESOLVE

        if (loaded)
            pw_init (nullptr, nullptr);
    }

    bool loaded = false;
};

#undef JUCE_PIPEWIRE_FUNCTIONS

// Only to be used once Library::get() has succeeded, which it has before any of the types below exist.
static const Library& lib()
{
    return *Library::get();
}

//==============================================================================
using Props = std::vector<std::pair<const char*, String>>;

static pw_properties* makeProperties (const Props& props)
{
    std::vector<spa_dict_item> items;

    for (const auto& [key, value] : props)
        items.push_back ({ key, value.toRawUTF8() });

    spa_dict dict{};
    dict.n_items = (uint32_t) items.size();
    dict.items = items.data();

    return lib().pw_properties_new_dict (&dict);
}

static String lookup (const spa_dict* dict, const char* key)
{
    const auto* value = dict != nullptr ? spa_dict_lookup (dict, key) : nullptr;
    return value != nullptr ? String::fromUTF8 (value) : String();
}

//==============================================================================
struct Node
{
    String name;         // node.name, which survives replugging and reboots
    String description;  // the name to display
    bool isSource = false;
    bool isSink = false;
};

struct Port
{
    uint32_t id = SPA_ID_INVALID;
    int64 serial = -1;   // unlike the id, this is never reused
    uint32_t nodeId = SPA_ID_INVALID;
    int index = 0;
    bool isCapture = false;
    String channel;
};

struct Device
{
    String displayName;
    String nodeName;
};

struct GraphSettings
{
    int rate = 48000;
    Array<int> allowedRates;
    int quantum = 1024, minQuantum = 32, maxQuantum = 2048;
    int forcedQuantum = 0, forcedRate = 0;  // 0 if not forced
};

//==============================================================================
/*  A connection to the PipeWire daemon, with a live copy of its list of audio devices.

    PipeWire makes its callbacks on a thread of its own, with the loop lock held. Everything else that
    accesses the copy, or any PipeWire object, must take that lock.
*/
class Connection
{
public:
    // The remote is the name or absolute path of the daemon's socket, or empty for the default.
    Connection (const String& remote, std::function<void()> onGraphChange)
        : graphChanged (std::move (onGraphChange))
    {
        connected = connect (remote);
    }

    ~Connection()
    {
        if (loop != nullptr)
            lib().pw_thread_loop_stop (loop);

        // The loop's thread has finished, so there can't be any callbacks from here on.

        for (auto& metadata : metadataObjects)
            lib().pw_proxy_destroy (metadata->proxy);

        if (registry != nullptr)
            lib().pw_proxy_destroy (reinterpret_cast<pw_proxy*> (registry));

        if (core != nullptr)
            lib().pw_core_disconnect (core);

        if (context != nullptr)
            lib().pw_context_destroy (context);

        if (loop != nullptr)
            lib().pw_thread_loop_destroy (loop);
    }

    struct ScopedLoopLock
    {
        explicit ScopedLoopLock (const Connection& c) : loop (c.loop)  { lib().pw_thread_loop_lock (loop); }
        ~ScopedLoopLock()                                              { lib().pw_thread_loop_unlock (loop); }

        pw_thread_loop* loop;

        JUCE_DECLARE_NON_COPYABLE (ScopedLoopLock)
    };

    bool isConnected() const        { return connected; }
    pw_core* getCore() const        { return core; }

    // This changes whenever a device or port comes or goes.
    int getGeneration() const       { return generation; }

    GraphSettings getSettings() const
    {
        const ScopedLoopLock lock (*this);
        return settings;
    }

    // The devices that have at least one usable port.
    std::vector<Device> getDevices (bool inputs) const
    {
        const ScopedLoopLock lock (*this);
        std::vector<Device> devices;

        for (const auto& [id, node] : nodes)
            if ((inputs ? node.isSource : node.isSink) && ! getPortsOfNode (id, inputs).empty())
                devices.push_back ({ node.description, node.name });

        // Identical interfaces have the same description, so add the node name to tell them apart.
        const auto original = devices;

        for (size_t i = 0; i < devices.size(); ++i)
        {
            const auto numWithSameName = std::count_if (original.begin(), original.end(), [&] (const auto& d)
            {
                return d.displayName == original[i].displayName;
            });

            if (numWithSameName > 1)
                devices[i].displayName << " (" << devices[i].nodeName << ")";
        }

        return devices;
    }

    String getDefaultNodeName (bool input) const
    {
        const ScopedLoopLock lock (*this);
        return input ? defaultSource : defaultSink;
    }

    // A device's ports in channel order, or nothing if it's unplugged.
    std::vector<Port> getPorts (const String& nodeName, bool capture) const
    {
        const ScopedLoopLock lock (*this);

        for (const auto& [id, node] : nodes)
            if (node.name == nodeName && (capture ? node.isSource : node.isSink))
                return getPortsOfNode (id, capture);

        return {};
    }

    /*  Returns true if any of these devices dictates the buffer size.

        Pro-audio profiles run the graph from the card's own interrupts. The size is fixed when the card
        is opened, and overrides the node.latency of every client until the card has been closed again,
        which happens a few seconds after it was last used.
    */
    bool hasFixedBufferSize (const StringArray& nodeNames)
    {
        struct Probe
        {
            pw_proxy* proxy = nullptr;
            spa_hook hook{};
            bool fixedSize = false;
        };

        std::vector<std::unique_ptr<Probe>> probes;

        pw_node_events events{};
        events.version = PW_VERSION_NODE_EVENTS;
        events.info = [] (void* data, const pw_node_info* info)
        {
            // Later updates only contain what has changed, which often excludes the properties.
            if ((info->change_mask & PW_NODE_CHANGE_MASK_PROPS) != 0)
                static_cast<Probe*> (data)->fixedSize = lookup (info->props, "api.alsa.disable-tsched") == "true";
        };

        {
            const ScopedLoopLock lock (*this);

            for (const auto& [id, node] : nodes)
            {
                if (! nodeNames.contains (node.name))
                    continue;

                auto probe = std::make_unique<Probe>();
                probe->proxy = static_cast<pw_proxy*> (pw_registry_bind (registry, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));

                if (probe->proxy == nullptr)
                    continue;

                pw_node_add_listener (reinterpret_cast<pw_node*> (probe->proxy), &probe->hook, &events, probe.get());
                probes.push_back (std::move (probe));
            }
        }

        waitForPendingEvents();

        const ScopedLoopLock lock (*this);
        auto fixedSize = false;

        for (auto& probe : probes)
        {
            fixedSize = fixedSize || probe->fixedSize;
            spa_hook_remove (&probe->hook);
            lib().pw_proxy_destroy (probe->proxy);
        }

        return fixedSize;
    }

private:
    struct Metadata
    {
        Connection* owner = nullptr;
        bool isSettings = false;
        pw_proxy* proxy = nullptr;
        spa_hook hook{};
    };

    bool connect (const String& remote)
    {
        const auto& pw = lib();
        loop = pw.pw_thread_loop_new ("JUCE PipeWire", nullptr);

        if (loop == nullptr)
            return false;

        // The module that gives the audio thread realtime priority is loaded by client.conf since
        // PipeWire 1.3. In earlier versions, only client-rt.conf does this.
        const auto version = StringArray::fromTokens (pw.pw_get_library_version(), ".", "");
        const auto needsRealtimeConfig = version[0].getIntValue() * 1000 + version[1].getIntValue() < 1003;

        const Props basicProps { { PW_KEY_APP_NAME, getClientName() } };
        auto props = basicProps;

        if (needsRealtimeConfig)
            props.push_back ({ PW_KEY_CONFIG_NAME, "client-rt.conf" });

        auto* pwLoop = pw.pw_thread_loop_get_loop (loop);
        context = pw.pw_context_new (pwLoop, makeProperties (props), 0);

        if (context == nullptr && needsRealtimeConfig)
            context = pw.pw_context_new (pwLoop, makeProperties (basicProps), 0);

        if (context == nullptr || pw.pw_thread_loop_start (loop) != 0)
            return false;

        {
            const ScopedLoopLock lock (*this);

            core = pw.pw_context_connect (context,
                                          remote.isNotEmpty() ? makeProperties ({ { PW_KEY_REMOTE_NAME, remote } }) : nullptr,
                                          0);

            if (core == nullptr)
                return false;

            coreEvents.version = PW_VERSION_CORE_EVENTS;
            coreEvents.done = [] (void* data, uint32_t id, int seq)
            {
                if (id == PW_ID_CORE)
                    static_cast<Connection*> (data)->lastSync = seq;
            };
            coreEvents.error = [] (void* data, uint32_t id, int, int res, [[maybe_unused]] const char* message)
            {
                DBG ("PipeWire error: " << String::fromUTF8 (message));

                if (id == PW_ID_CORE && res == -EPIPE)
                    static_cast<Connection*> (data)->connectionLost();
            };
            pw_core_add_listener (core, &coreHook, &coreEvents, this);

            registry = pw_core_get_registry (core, PW_VERSION_REGISTRY, 0);

            if (registry == nullptr)
                return false;

            registryEvents.version = PW_VERSION_REGISTRY_EVENTS;
            registryEvents.global = [] (void* data, uint32_t id, uint32_t, const char* type, uint32_t, const spa_dict* dict)
            {
                static_cast<Connection*> (data)->objectAdded (id, type, dict);
            };
            registryEvents.global_remove = [] (void* data, uint32_t id)
            {
                static_cast<Connection*> (data)->objectRemoved (id);
            };
            pw_registry_add_listener (registry, &registryHook, &registryEvents, this);
        }

        // The first round trip delivers the list of objects, and the second delivers the contents of the
        // metadata objects that were found in that list.
        return waitForPendingEvents() && waitForPendingEvents();
    }

    bool waitForPendingEvents()
    {
        const auto seq = std::invoke ([&]
        {
            const ScopedLoopLock lock (*this);
            return pw_core_sync (core, PW_ID_CORE, 0);
        });

        const auto start = Time::getMillisecondCounter();

        while (lastSync != seq)
        {
            if (Time::getMillisecondCounter() - start > connectTimeoutMs)
                return false;

            Thread::sleep (1);
        }

        return true;
    }

    void notifyGraphChanged()
    {
        ++generation;
        graphChanged();
    }

    void connectionLost()
    {
        connected = false;
        nodes.clear();
        ports.clear();
        notifyGraphChanged();
    }

    void objectAdded (uint32_t id, const char* type, const spa_dict* dict)
    {
        if (spa_streq (type, PW_TYPE_INTERFACE_Node))
        {
            // This is one of Audio/Source, Audio/Source/Virtual, Audio/Sink, Audio/Duplex.
            const auto mediaClass = lookup (dict, PW_KEY_MEDIA_CLASS);
            const auto isDuplex = mediaClass.startsWith ("Audio/Duplex");

            Node node;
            node.isSource = isDuplex || mediaClass.startsWith ("Audio/Source");
            node.isSink   = isDuplex || mediaClass.startsWith ("Audio/Sink");

            if (! node.isSource && ! node.isSink)
                return;

            node.name = lookup (dict, PW_KEY_NODE_NAME);
            node.description = lookup (dict, PW_KEY_NODE_DESCRIPTION);

            if (node.description.isEmpty())
                node.description = node.name;

            nodes[id] = node;
            notifyGraphChanged();
        }
        else if (spa_streq (type, PW_TYPE_INTERFACE_Port))
        {
            // The port.monitor property can't be used to tell the monitors of a sink from real inputs,
            // because virtual and duplex sources also set it on their capture ports. The class of the
            // node decides instead: see getPorts().
            if (! lookup (dict, PW_KEY_FORMAT_DSP).contains ("audio"))
                return;

            Port port;
            port.id = id;
            port.serial = lookup (dict, PW_KEY_OBJECT_SERIAL).getLargeIntValue();
            port.nodeId = (uint32_t) lookup (dict, PW_KEY_NODE_ID).getLargeIntValue();
            port.index = lookup (dict, PW_KEY_PORT_ID).getIntValue();
            port.isCapture = lookup (dict, PW_KEY_PORT_DIRECTION) == "out";
            port.channel = lookup (dict, PW_KEY_AUDIO_CHANNEL);
            ports[id] = port;

            if (nodes.count (port.nodeId) != 0)
                notifyGraphChanged();
        }
        else if (spa_streq (type, PW_TYPE_INTERFACE_Metadata))
        {
            const auto name = lookup (dict, PW_KEY_METADATA_NAME);

            if (name == "default" || name == "settings")
                bindMetadata (id, type, name == "settings");
        }
    }

    void objectRemoved (uint32_t id)
    {
        const auto numRemoved = nodes.erase (id) + ports.erase (id);

        if (numRemoved != 0)
            notifyGraphChanged();
    }

    void bindMetadata (uint32_t id, const char* type, bool isSettings)
    {
        auto* proxy = static_cast<pw_proxy*> (pw_registry_bind (registry, id, type, PW_VERSION_METADATA, 0));

        if (proxy == nullptr)
            return;

        metadataEvents.version = PW_VERSION_METADATA_EVENTS;
        metadataEvents.property = [] (void* data, uint32_t subject, const char* key, const char*, const char* value)
        {
            auto& metadata = *static_cast<Metadata*> (data);

            if (subject == PW_ID_CORE && key != nullptr)
                metadata.owner->metadataChanged (metadata.isSettings,
                                                 String::fromUTF8 (key),
                                                 value != nullptr ? String::fromUTF8 (value) : String());

            return 0;
        };

        auto metadata = std::make_unique<Metadata>();
        metadata->owner = this;
        metadata->isSettings = isSettings;
        metadata->proxy = proxy;
        pw_metadata_add_listener (reinterpret_cast<pw_metadata*> (proxy), &metadata->hook, &metadataEvents, metadata.get());
        metadataObjects.push_back (std::move (metadata));
    }

    void metadataChanged (bool isSettings, const String& key, const String& value)
    {
        if (! isSettings)
        {
            if (key == "default.audio.sink")
                defaultSink = JSON::parse (value).getProperty ("name", {}).toString();
            else if (key == "default.audio.source")
                defaultSource = JSON::parse (value).getProperty ("name", {}).toString();

            return;
        }

        if      (key == "clock.rate")           settings.rate          = value.getIntValue();
        else if (key == "clock.quantum")        settings.quantum       = value.getIntValue();
        else if (key == "clock.min-quantum")    settings.minQuantum    = value.getIntValue();
        else if (key == "clock.max-quantum")    settings.maxQuantum    = value.getIntValue();
        else if (key == "clock.force-quantum")  settings.forcedQuantum = value.getIntValue();
        else if (key == "clock.force-rate")     settings.forcedRate    = value.getIntValue();
        else if (key == "clock.allowed-rates")
        {
            // This looks like "[ 44100, 48000 ]"
            settings.allowedRates.clear();

            for (const auto& token : StringArray::fromTokens (value, "[], ", ""))
                if (token.getIntValue() > 0)
                    settings.allowedRates.addIfNotAlreadyThere (token.getIntValue());
        }
    }

    std::vector<Port> getPortsOfNode (uint32_t nodeId, bool capture) const
    {
        std::vector<Port> result;

        for (const auto& [id, port] : ports)
            if (port.nodeId == nodeId && port.isCapture == capture)
                result.push_back (port);

        std::sort (result.begin(), result.end(), [] (const auto& a, const auto& b) { return a.index < b.index; });
        return result;
    }

    std::function<void()> graphChanged;
    std::atomic<bool> connected { false };
    std::atomic<int> generation { 0 }, lastSync { -1 };

    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_registry* registry = nullptr;
    spa_hook coreHook{}, registryHook{};
    pw_core_events coreEvents{};
    pw_registry_events registryEvents{};
    pw_metadata_events metadataEvents{};
    std::vector<std::unique_ptr<Metadata>> metadataObjects;

    std::map<uint32_t, Node> nodes;
    std::map<uint32_t, Port> ports;
    String defaultSink, defaultSource;
    GraphSettings settings;

    JUCE_DECLARE_NON_COPYABLE (Connection)
};

//==============================================================================
class PipeWireAudioIODevice final : public AudioIODevice,
                                    private Timer
{
public:
    PipeWireAudioIODevice (std::shared_ptr<Connection> connectionToUse,
                           const Device& input,
                           const Device& output,
                           std::function<void()> onFormatChange)
        : AudioIODevice (output.displayName.isNotEmpty() ? output.displayName : input.displayName, pipeWireTypeName),
          inputName (input.displayName),
          outputName (output.displayName),
          connection (std::move (connectionToUse)),
          formatChanged (std::move (onFormatChange))
    {
        inputSide.nodeName = input.nodeName;
        inputSide.isInput = true;
        outputSide.nodeName = output.nodeName;
    }

    ~PipeWireAudioIODevice() override
    {
        close();
    }

    const String inputName, outputName;

    StringArray getOutputChannelNames() override    { return getChannelNames (outputSide); }
    StringArray getInputChannelNames() override     { return getChannelNames (inputSide); }

    Array<double> getAvailableSampleRates() override
    {
        const auto settings = connection->getSettings();
        Array<double> rates;

        if (settings.forcedRate > 0)
            rates.add (settings.forcedRate);
        else
            for (const auto rate : settings.allowedRates)
                rates.add (rate);

        // The graph may already be running at a rate that isn't in the list.
        rates.addIfNotAlreadyThere (getCurrentSampleRate());
        rates.sort();
        return rates;
    }

    Array<int> getAvailableBufferSizes() override
    {
        const auto settings = connection->getSettings();
        Array<int> sizes;

        if (settings.forcedQuantum > 0)
            sizes.add (settings.forcedQuantum);
        else
            for (int size = 16; size <= 8192; size *= 2)
                if (settings.minQuantum <= size && size <= jmin (settings.maxQuantum, largestCardSize))
                    sizes.add (size);

        sizes.addIfNotAlreadyThere (getCurrentBufferSizeSamples());
        sizes.sort();
        return sizes;
    }

    int getDefaultBufferSize() override                     { return connection->getSettings().quantum; }

    int getCurrentBufferSizeSamples() override
    {
        const int size = announcedSize;
        return size > 0 ? size : getDefaultBufferSize();
    }

    double getCurrentSampleRate() override
    {
        const int rate = announcedRate;
        return rate > 0 ? rate : connection->getSettings().rate;
    }

    int getCurrentBitDepth() override                       { return 32; }
    BigInteger getActiveOutputChannels() const override     { return outputSide.active; }
    BigInteger getActiveInputChannels() const override      { return inputSide.active; }

    // One graph cycle in each direction. This doesn't include the latency of the hardware.
    int getOutputLatencyInSamples() override                { return getCurrentBufferSizeSamples(); }
    int getInputLatencyInSamples() override                 { return getCurrentBufferSizeSamples(); }

    int getXRunCount() const noexcept override              { return xruns; }
    String getLastError() override                          { return lastError; }
    bool isOpen() override                                  { return filter != nullptr; }
    bool isPlaying() override                               { return callback != nullptr; }

    String open (const BigInteger& inputChannels, const BigInteger& outputChannels,
                 double sampleRate, int bufferSizeSamples) override
    {
        close();

        const auto rate = sampleRate > 0 ? roundToInt (sampleRate) : roundToInt (getCurrentSampleRate());
        const auto size = bufferSizeSamples > 0 ? bufferSizeSamples : getDefaultBufferSize();
        lastError = tryOpen (inputChannels, outputChannels, rate, size);

        if (lastError.isNotEmpty())
            close();

        return lastError;
    }

    void close() override
    {
        stopTimer();
        stop();

        if (filter != nullptr)
        {
            const Connection::ScopedLoopLock lock (*connection);

            for (auto* side : { &inputSide, &outputSide })
                for (auto& channel : side->channels)
                    if (channel->link != nullptr)
                        lib().pw_proxy_destroy (channel->link);

            // This removes the node from the audio thread before it returns.
            lib().pw_filter_destroy (filter);
            filter = nullptr;
        }

        for (auto* side : { &inputSide, &outputSide })
        {
            side->channels.clear();
            side->active.clear();
        }

        announcedRate = 0;
        announcedSize = 0;
    }

    void start (AudioIODeviceCallback* newCallback) override
    {
        if (! isOpen() || newCallback == callback)
            return;

        if (newCallback != nullptr)
            newCallback->audioDeviceAboutToStart (this);

        auto* const oldCallback = callback;

        {
            const ScopedLock lock (callbackLock);
            callback = newCallback;
        }

        if (oldCallback != nullptr)
            oldCallback->audioDeviceStopped();
    }

    void stop() override
    {
        start (nullptr);
    }

private:
    // One of our own ports, which belongs to one channel of a device.
    struct Channel
    {
        int deviceChannel = 0;
        String portName;
        void* port = nullptr;
        pw_proxy* link = nullptr;
        spa_hook linkHook{};

        // The device port that this was last linked to. When a device is plugged in again, its ports have
        // new serials, and are linked again. If the user removed the link in a patch bay, the serial is
        // still the same, and the link isn't restored.
        int64 linkedSerial = -1;
    };

    struct Side
    {
        String nodeName;
        bool isInput = false;
        BigInteger active;
        std::vector<std::unique_ptr<Channel>> channels;
    };

    StringArray getChannelNames (const Side& side) const
    {
        StringArray names;

        for (const auto& port : connection->getPorts (side.nodeName, side.isInput))
        {
            String channelName (side.isInput ? "Input " : "Output ");
            channelName << names.size() + 1;

            // Pro-audio profiles number their channels as AUX0, AUX1 etc., which isn't worth showing.
            if (port.channel.isNotEmpty() && ! port.channel.startsWith ("AUX") && port.channel != "UNK")
                channelName << " (" << port.channel << ")";

            names.add (channelName);
        }

        return names;
    }

    String tryOpen (const BigInteger& inputs, const BigInteger& outputs, int rate, int bufferSize)
    {
        if (! connection->isConnected())
            return "PipeWire isn't running";

        const auto& pw = lib();
        requestedSize = bufferSize;
        numCycles = 0;
        xruns = 0;
        nextPosition = 0;
        silence.assign (maxCycleFrames, 0.0f);
        discard.assign (maxCycleFrames, 0.0f);

        const auto clientName = getClientName();

        Props props { { PW_KEY_NODE_NAME,        clientName },
                      { PW_KEY_NODE_DESCRIPTION, clientName },
                      { PW_KEY_MEDIA_TYPE,       "Audio" },
                      { PW_KEY_MEDIA_CATEGORY,   "Duplex" },
                      { PW_KEY_MEDIA_ROLE,       "DSP" },
                      { PW_KEY_NODE_LATENCY,     String (bufferSize) + "/" + String (rate) },
                      { PW_KEY_NODE_RATE,        "1/" + String (rate) } };

        // PipeWire only reopens such a card with our size if the size is forced. Other devices follow
        // node.latency, which leaves room for the requests of other apps.
        sizeIsFixedByCard = connection->hasFixedBufferSize ({ inputSide.nodeName, outputSide.nodeName });

        if (sizeIsFixedByCard)
            props.push_back ({ PW_KEY_NODE_FORCE_QUANTUM, String (bufferSize) });

        {
            const Connection::ScopedLoopLock lock (*connection);

            filter = pw.pw_filter_new (connection->getCore(), clientName.toRawUTF8(), makeProperties (props));

            if (filter == nullptr)
                return "Couldn't create a PipeWire node";

            filterEvents.version = PW_VERSION_FILTER_EVENTS;
            filterEvents.process = [] (void* data, spa_io_position* position)
            {
                static_cast<PipeWireAudioIODevice*> (data)->process (position);
            };
            filterHook = {};
            pw.pw_filter_add_listener (filter, &filterHook, &filterEvents, this);

            if (! addChannels (inputSide, inputs) || ! addChannels (outputSide, outputs))
                return "Couldn't create the PipeWire ports";

            if (inputSide.channels.empty() && outputSide.channels.empty())
                return "The audio device has no channels to open";

            inputPointers.assign (inputSide.channels.size(), nullptr);
            outputPointers.assign (outputSide.channels.size(), nullptr);

            if (pw.pw_filter_connect (filter, PW_FILTER_FLAG_RT_PROCESS, nullptr, 0) < 0)
                return "Couldn't connect to the PipeWire graph";
        }

        const auto startTime = Time::getMillisecondCounter();

        const auto waitUntil = [&] (auto&& condition)
        {
            while (! condition())
            {
                if (! connection->isConnected() || Time::getMillisecondCounter() - startTime > openTimeoutMs)
                    return false;

                Thread::sleep (2);
            }

            return true;
        };

        // Links refer to our node by its id, which it only has once the server knows about it.
        const auto nodeIsReady = [&]
        {
            const Connection::ScopedLoopLock lock (*connection);
            return pw.pw_filter_get_node_id (filter) != SPA_ID_INVALID
                && pw.pw_filter_get_state (filter, nullptr) >= PW_FILTER_STATE_PAUSED;
        };

        if (! waitUntil (nodeIsReady))
            return "PipeWire didn't accept the audio node";

        linkedGeneration = connection->getGeneration();
        updateLinks();

        // The first cycles may still have the size that the graph used before we joined it, so give it
        // time to settle before looking at the real format.
        if (! waitUntil ([&] { return numCycles >= 3; }))
            return "PipeWire didn't start the audio device";

        // The most recent client to force a size wins, and that's us. If we still get less than we asked
        // for, that is all that the card's own buffer has room for, so don't offer any more.
        if (sizeIsFixedByCard && graphSize < requestedSize && connection->getSettings().forcedQuantum == 0)
            largestCardSize = graphSize;

        announceFormat();
        startTimerHz (10);
        return {};
    }

    // The loop lock must be held when calling this.
    bool addChannels (Side& side, const BigInteger& wanted)
    {
        const auto numAvailable = (int) connection->getPorts (side.nodeName, side.isInput).size();
        side.active = wanted;

        if (const auto numExcess = wanted.getHighestBit() + 1 - numAvailable; numExcess > 0)
            side.active.setRange (numAvailable, numExcess, false);

        for (auto i = side.active.findNextSetBit (0); i >= 0; i = side.active.findNextSetBit (i + 1))
        {
            auto channel = std::make_unique<Channel>();
            channel->deviceChannel = i;
            channel->portName = (side.isInput ? "input_" : "output_") + String (i + 1);
            channel->port = lib().pw_filter_add_port (filter,
                                                      side.isInput ? PW_DIRECTION_INPUT : PW_DIRECTION_OUTPUT,
                                                      PW_FILTER_PORT_FLAG_MAP_BUFFERS,
                                                      sizeof (void*),
                                                      makeProperties ({ { PW_KEY_FORMAT_DSP, "32 bit float mono audio" },
                                                                        { PW_KEY_PORT_NAME, channel->portName } }),
                                                      nullptr,
                                                      0);

            if (channel->port == nullptr)
                return false;

            side.channels.push_back (std::move (channel));
        }

        return true;
    }

    // Links each channel to its device port, unless it has been linked to that port before.
    void updateLinks()
    {
        const Connection::ScopedLoopLock lock (*connection);

        for (auto* side : { &inputSide, &outputSide })
        {
            const auto ports = connection->getPorts (side->nodeName, side->isInput);

            for (auto& channel : side->channels)
                if (isPositiveAndBelow (channel->deviceChannel, (int) ports.size()))
                    if (const auto& port = ports[(size_t) channel->deviceChannel]; port.serial != channel->linkedSerial)
                        createLink (*channel, port, side->isInput);
        }
    }

    // The loop lock must be held when calling this.
    void createLink (Channel& channel, const Port& devicePort, bool isInput)
    {
        if (channel.link != nullptr)
            lib().pw_proxy_destroy (channel.link);

        const std::pair<String, String> ours   { lib().pw_filter_get_node_id (filter), channel.portName };
        const std::pair<String, String> theirs { devicePort.nodeId, devicePort.id };
        const auto& source      = isInput ? theirs : ours;
        const auto& destination = isInput ? ours : theirs;

        auto* props = makeProperties ({ { PW_KEY_LINK_OUTPUT_NODE, source.first },
                                        { PW_KEY_LINK_OUTPUT_PORT, source.second },
                                        { PW_KEY_LINK_INPUT_NODE,  destination.first },
                                        { PW_KEY_LINK_INPUT_PORT,  destination.second } });

        channel.link = static_cast<pw_proxy*> (pw_core_create_object (connection->getCore(),
                                                                      "link-factory",
                                                                      PW_TYPE_INTERFACE_Link,
                                                                      PW_VERSION_LINK,
                                                                      &props->dict,
                                                                      0));
        lib().pw_properties_free (props);

        if (channel.link == nullptr)
            return;

        channel.linkedSerial = devicePort.serial;

        linkEvents.version = PW_VERSION_PROXY_EVENTS;
        linkEvents.removed = [] (void* data)
        {
            lib().pw_proxy_destroy (static_cast<Channel*> (data)->link);
        };
        linkEvents.destroy = [] (void* data)
        {
            auto& c = *static_cast<Channel*> (data);
            spa_hook_remove (&c.linkHook);
            c.link = nullptr;
        };
        linkEvents.error = [] (void*, int, int, [[maybe_unused]] const char* message)
        {
            DBG ("PipeWire link failed: " << String::fromUTF8 (message));
        };

        channel.linkHook = {};
        lib().pw_proxy_add_listener (channel.link, &channel.linkHook, &linkEvents, &channel);
    }

    /*  The size that is reported is a maximum. The selected size covers any shorter cycles, so playback
        isn't interrupted when other apps join or leave the graph. A card that fixes the size isn't
        affected by other apps, so in that case this is the real size.
    */
    int getSizeToAnnounce() const
    {
        return sizeIsFixedByCard ? graphSize.load() : jmax (requestedSize, graphSize.load());
    }

    void announceFormat()
    {
        announcedSize = getSizeToAnnounce();
        announcedRate = graphRate.load();
    }

    void timerCallback() override
    {
        if (const auto generation = connection->getGeneration(); generation != linkedGeneration)
        {
            linkedGeneration = generation;

            if (connection->isConnected())
                updateLinks();
        }

        if (graphRate == announcedRate && getSizeToAnnounce() == announcedSize)
            return;

        // The format of the graph has changed, so the callback needs to prepare for the new one.
        auto* const currentCallback = callback;
        stop();
        announceFormat();
        start (currentCallback);

        formatChanged();  // This may delete the device, so don't do anything after this!
    }

    // Called on the audio thread.
    void process (const spa_io_position* position)
    {
        if (position == nullptr)
            return;

        const auto& clock = position->clock;
        const auto numFrames = (int) clock.duration;
        const auto rate = (int) clock.rate.denom;

        // The clock advances by the length of each cycle, whether or not we ran in time, so a jump means
        // that cycles were missed. The count starts again if the rate changes, or if another device
        // starts driving the graph.
        if (clock.id == clockId && rate == graphRate && nextPosition != 0 && clock.position != nextPosition)
            ++xruns;

        clockId = clock.id;
        nextPosition = clock.position + clock.duration;

        graphSize = numFrames;
        graphRate = rate;
        ++numCycles;

        if (! isPositiveAndNotGreaterThan (numFrames, maxCycleFrames))
            return;

        // A port has no buffer if nothing is linked to it.
        for (size_t i = 0; i < inputPointers.size(); ++i)
        {
            const auto* buffer = static_cast<const float*> (lib().pw_filter_get_dsp_buffer (inputSide.channels[i]->port, (uint32_t) numFrames));
            inputPointers[i] = buffer != nullptr ? buffer : silence.data();
        }

        for (size_t i = 0; i < outputPointers.size(); ++i)
        {
            auto* buffer = static_cast<float*> (lib().pw_filter_get_dsp_buffer (outputSide.channels[i]->port, (uint32_t) numFrames));
            outputPointers[i] = buffer != nullptr ? buffer : discard.data();
        }

        // The lock is only contended while the callback is being swapped. Output silence during that time,
        // and also until the callback has been prepared for a new sample rate or a larger block size.
        const ScopedTryLock lock (callbackLock);

        if (lock.isLocked() && callback != nullptr && rate == announcedRate && numFrames <= announcedSize)
        {
            callback->audioDeviceIOCallbackWithContext (inputPointers.data(), (int) inputPointers.size(),
                                                        outputPointers.data(), (int) outputPointers.size(),
                                                        numFrames, {});
        }
        else
        {
            for (auto* output : outputPointers)
                FloatVectorOperations::clear (output, numFrames);
        }
    }

    std::shared_ptr<Connection> connection;
    Side inputSide, outputSide;
    std::function<void()> formatChanged;
    String lastError;

    pw_filter* filter = nullptr;
    spa_hook filterHook{};
    pw_filter_events filterEvents{};
    pw_proxy_events linkEvents{};
    int linkedGeneration = 0;

    int requestedSize = 0;
    bool sizeIsFixedByCard = false;
    int largestCardSize = std::numeric_limits<int>::max();
    std::atomic<int> announcedSize { 0 }, announcedRate { 0 };

    CriticalSection callbackLock;
    AudioIODeviceCallback* callback = nullptr;

    // These are written by the audio thread.
    std::atomic<int> graphSize { 0 }, graphRate { 0 }, numCycles { 0 }, xruns { 0 };
    uint32_t clockId = SPA_ID_INVALID;
    uint64_t nextPosition = 0;
    std::vector<const float*> inputPointers;
    std::vector<float*> outputPointers;
    std::vector<float> silence, discard;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PipeWireAudioIODevice)
};

//==============================================================================
class PipeWireAudioIODeviceType final : public AudioIODeviceType,
                                        private AsyncUpdater,
                                        private Timer
{
public:
    // See Connection for the meaning of the argument.
    explicit PipeWireAudioIODeviceType (const String& remoteToUse = {})
        : AudioIODeviceType (pipeWireTypeName),
          remote (remoteToUse)
    {
    }

    ~PipeWireAudioIODeviceType() override
    {
        // The devices share the connection, so they must be deleted before their type.
        jassert (connection == nullptr || connection.use_count() == 1);

        connection.reset();
        cancelPendingUpdate();
    }

    void scanForDevices() override
    {
        if (connection == nullptr || ! connection->isConnected())
        {
            connection = std::make_shared<Connection> (remote, [this] { triggerAsyncUpdate(); });

            if (! connection->isConnected())
                connection.reset();
        }

        // If PipeWire has been running before, wait for it to come back.
        if (connection != nullptr)
            stopTimer();
        else if (hasEverConnected)
            startTimer (2000);

        hasEverConnected = hasEverConnected || connection != nullptr;

        inputs  = connection != nullptr ? connection->getDevices (true)  : std::vector<Device>();
        outputs = connection != nullptr ? connection->getDevices (false) : std::vector<Device>();

        if (! hasScanned)
            reportedNames = getAllNames();

        hasScanned = true;
    }

    StringArray getDeviceNames (bool wantInputNames) const override
    {
        jassert (hasScanned); // need to call scanForDevices() before doing this

        StringArray names;

        for (const auto& device : wantInputNames ? inputs : outputs)
            names.add (device.displayName);

        return names;
    }

    int getDefaultDeviceIndex (bool forInput) const override
    {
        jassert (hasScanned); // need to call scanForDevices() before doing this

        if (connection == nullptr)
            return 0;

        const auto name = connection->getDefaultNodeName (forInput);
        const auto& devices = forInput ? inputs : outputs;
        const auto iter = std::find_if (devices.begin(), devices.end(), [&] (const auto& d) { return d.nodeName == name; });

        return iter != devices.end() ? (int) std::distance (devices.begin(), iter) : 0;
    }

    int getIndexOfDevice (AudioIODevice* device, bool asInput) const override
    {
        jassert (hasScanned); // need to call scanForDevices() before doing this

        if (auto* d = dynamic_cast<PipeWireAudioIODevice*> (device))
            return getDeviceNames (asInput).indexOf (asInput ? d->inputName : d->outputName);

        return -1;
    }

    bool hasSeparateInputsAndOutputs() const override    { return true; }

    AudioIODevice* createDevice (const String& outputDeviceName, const String& inputDeviceName) override
    {
        jassert (hasScanned); // need to call scanForDevices() before doing this

        const auto input  = findDevice (inputs, inputDeviceName);
        const auto output = findDevice (outputs, outputDeviceName);

        if (connection == nullptr || (input.nodeName.isEmpty() && output.nodeName.isEmpty()))
            return nullptr;

        return new PipeWireAudioIODevice (connection, input, output, [this] { callDeviceChangeListeners(); });
    }

private:
    static Device findDevice (const std::vector<Device>& devices, const String& name)
    {
        const auto iter = std::find_if (devices.begin(), devices.end(), [&] (const auto& d) { return d.displayName == name; });
        return iter != devices.end() ? *iter : Device{};
    }

    StringArray getAllNames() const
    {
        StringArray names;

        for (const auto& device : inputs)
            names.add ("in: " + device.displayName);

        for (const auto& device : outputs)
            names.add ("out: " + device.displayName);

        return names;
    }

    void handleAsyncUpdate() override
    {
        scanForDevices();

        // A new device causes a burst of changes, but should only be reported once.
        if (const auto names = getAllNames(); names != reportedNames)
        {
            reportedNames = names;
            callDeviceChangeListeners();
        }
    }

    void timerCallback() override
    {
        handleAsyncUpdate();
    }

    const String remote;
    std::shared_ptr<Connection> connection;
    std::vector<Device> inputs, outputs;
    StringArray reportedNames;
    bool hasScanned = false, hasEverConnected = false;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (PipeWireAudioIODeviceType)
};

} // namespace juce::PipeWireClasses
