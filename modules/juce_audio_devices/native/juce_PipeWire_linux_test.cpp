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

namespace juce::detail
{
bool dispatchNextMessageOnSystemQueue (bool returnIfNoPendingMessages);
} // namespace juce::detail

namespace juce::PipeWireClasses
{

/*  Runs a private PipeWire daemon that only has virtual devices, and no session manager, so that nothing
    but the device under test creates any links. The user's own PipeWire session isn't involved.
*/
class TestDaemon
{
public:
    TestDaemon()
    {
        directory.createDirectory();
        directory.getChildFile ("daemon.conf").replaceWithText (config);
        start();
    }

    ~TestDaemon()
    {
        unplugMicrophone();
        stop();
        directory.deleteRecursively();
    }

    static bool isAvailable()
    {
        ChildProcess process;
        return process.start (StringArray { "pipewire", "--version" })
            && process.readAllProcessOutput().contains ("libpipewire");
    }

    String getSocketPath() const    { return getSocket().getFullPathName(); }

    void start()
    {
        daemon.start (withEnvironment ({ "pipewire", "-c", directory.getChildFile ("daemon.conf").getFullPathName() }));

        for (int i = 0; i < 500 && ! getSocket().exists(); ++i)
            Thread::sleep (10);
    }

    void stop()
    {
        daemon.kill();
        daemon.waitForProcessToFinish (2000);
        getSocket().deleteFile();
    }

    String run (const StringArray& command) const
    {
        ChildProcess process;

        if (! process.start (withEnvironment (command)))
            return {};

        const auto output = process.readAllProcessOutput();
        process.waitForProcessToFinish (5000);
        return output;
    }

    void setMetadata (const String& metadataName, const String& key, const String& value) const
    {
        run ({ "pw-metadata", "-n", metadataName, "0", key, value });
    }

    int countLinks() const
    {
        const auto lines = StringArray::fromLines (run ({ "pw-link", "-l" }));
        return (int) std::count_if (lines.begin(), lines.end(), [] (const auto& line) { return line.contains ("|->"); });
    }

    // Adds a capture device, which exists for as long as the connection that created it.
    void plugInMicrophone (const Props& extraProperties = {})
    {
        Props props { { PW_KEY_FACTORY_NAME,        "support.null-audio-sink" },
                      { PW_KEY_NODE_NAME,           "test.mic" },
                      { PW_KEY_NODE_DESCRIPTION,    "Test Mic" },
                      { PW_KEY_MEDIA_CLASS,         "Audio/Source/Virtual" },
                      { "audio.position",           "[ MONO ]" },
                      { "adapter.auto-port-config", "{ mode = dsp monitor = true position = preserve }" } };
        props.insert (props.end(), extraProperties.begin(), extraProperties.end());

        microphone = std::make_unique<Connection> (getSocketPath(), [] {});

        if (! microphone->isConnected())
            return;

        const Connection::ScopedLoopLock lock (*microphone);
        auto* properties = makeProperties (props);
        microphoneNode = static_cast<pw_proxy*> (pw_core_create_object (microphone->getCore(),
                                                                        "adapter",
                                                                        PW_TYPE_INTERFACE_Node,
                                                                        PW_VERSION_NODE,
                                                                        &properties->dict,
                                                                        0));
        lib().pw_properties_free (properties);
    }

    void unplugMicrophone()
    {
        if (microphoneNode != nullptr)
        {
            const Connection::ScopedLoopLock lock (*microphone);
            lib().pw_proxy_destroy (std::exchange (microphoneNode, nullptr));
        }

        microphone.reset();
    }

private:
    File getSocket() const      { return directory.getChildFile ("pipewire-0"); }

    StringArray withEnvironment (const StringArray& command) const
    {
        StringArray result { "env", "PIPEWIRE_RUNTIME_DIR=" + directory.getFullPathName() };
        result.addArray (command);
        return result;
    }

    // A duplex null device plays its inputs back on its outputs, so it acts as a loopback.
    static constexpr auto config = R"(
        context.properties = {
            core.daemon = true
            core.name   = pipewire-0
            default.clock.rate          = 48000
            default.clock.allowed-rates = [ 44100 48000 ]
            default.clock.quantum       = 1024
            default.clock.min-quantum   = 32
            default.clock.max-quantum   = 2048
        }
        context.spa-libs = {
            audio.convert.* = audioconvert/libspa-audioconvert
            support.*       = support/libspa-support
        }
        context.modules = [
            { name = libpipewire-module-protocol-native }
            { name = libpipewire-module-metadata }
            { name = libpipewire-module-spa-node-factory }
            { name = libpipewire-module-client-node }
            { name = libpipewire-module-access }
            { name = libpipewire-module-adapter }
            { name = libpipewire-module-link-factory }
        ]
        context.objects = [
            { factory = metadata args = { metadata.name = default } }
            { factory = adapter args = {
                factory.name = support.null-audio-sink
                node.name = test.loopback
                node.description = "Loopback Interface"
                media.class = Audio/Duplex
                audio.position = [ AUX0 AUX1 AUX2 AUX3 ]
                adapter.auto-port-config = { mode = dsp monitor = true position = preserve }
            } }
            { factory = adapter args = {
                factory.name = support.null-audio-sink
                node.name = test.sink
                node.description = "Test Speakers"
                media.class = Audio/Sink
                audio.position = [ FL FR ]
                adapter.auto-port-config = { mode = dsp monitor = true position = preserve }
            } }
        ]
    )";

    const File directory = File::createTempFile ("pipewire");
    ChildProcess daemon;
    std::unique_ptr<Connection> microphone;
    pw_proxy* microphoneNode = nullptr;
};

//==============================================================================
class PipeWireTests final : public UnitTest
{
public:
    PipeWireTests() : UnitTest ("PipeWire", UnitTestCategories::audio) {}

    void runTest() override
    {
        if (Library::get() == nullptr || ! TestDaemon::isAvailable())
        {
            beginTest ("PipeWire");
            logMessage ("Skipping these tests, because PipeWire isn't installed");
            return;
        }

        ScopedJuceInitialiser_GUI libraryInitialiser;

        beginTest ("Devices are listed with their properties, and without the monitors of the outputs");
        {
            TestSession session (*this);

            expect (session.type.getDeviceNames (true) == StringArray { loopback });
            expect (session.type.getDeviceNames (false).contains (speakers));

            const std::unique_ptr<AudioIODevice> device (session.type.createDevice (speakers, loopback));
            expect (device->getInputChannelNames() == StringArray { "Input 1", "Input 2", "Input 3", "Input 4" });
            expect (device->getOutputChannelNames() == StringArray { "Output 1 (FL)", "Output 2 (FR)" });
            expect (device->getAvailableSampleRates() == Array<double> { 44100, 48000 });
            expect (device->getAvailableBufferSizes() == Array<int> { 32, 64, 128, 256, 512, 1024, 2048 });
        }

        beginTest ("The default device is the one chosen in PipeWire");
        {
            TestSession session (*this);

            for (const auto& [node, displayName] : { std::pair { "test.sink", speakers }, std::pair { "test.loopback", loopback } })
            {
                session.daemon.setMetadata ("default", "default.audio.sink", "{ \"name\": \"" + String (node) + "\" }");
                expectEventually ([&, expected = String (displayName)]
                {
                    return session.type.getDeviceNames (false)[session.type.getDefaultDeviceIndex (false)] == expected;
                });
            }
        }

        beginTest ("The device runs at the requested buffer size");
        {
            TestSession session (*this);

            for (const auto size : { 64, 256 })
            {
                session.open (speakers, loopback, { 0 }, { 0, 1 }, size);
                expectEquals (session.device->getCurrentBufferSizeSamples(), size);
                expectEquals (session.device->getCurrentSampleRate(), 48000.0);
                expectEventually ([&] { return session.callback.lastSize == size; });
                expect (! session.callback.oversized);
            }
        }

        beginTest ("Exactly the selected channels are connected");
        {
            TestSession session (*this);

            // Outputs 2 and 4 carry 0.1 and 0.2, and the device loops them back to inputs 2 and 4.
            session.open (loopback, loopback, { 3 }, { 1, 3 }, 128);
            expectEventually ([&] { return std::abs (session.callback.firstInput - 0.2f) < 1.0e-6f; });
            expectEquals (session.callback.numInputs.load(), 1);
            expectEquals (session.callback.numOutputs.load(), 2);
            expect (session.device->getActiveInputChannels() == makeMask ({ 3 }));
            expect (session.device->getActiveOutputChannels() == makeMask ({ 1, 3 }));
            expectEquals (session.daemon.countLinks(), 3);

            session.device.reset();
            expectEventually ([&] { return session.daemon.countLinks() == 0; });
        }

        beginTest ("Channels that the device doesn't have are ignored");
        {
            TestSession session (*this);
            session.open (speakers, {}, {}, { 0, 1, 2, 3 }, 128);
            expect (session.device->getActiveOutputChannels() == makeMask ({ 0, 1 }));
        }

        beginTest ("The callback is prepared again when the format of the graph changes");
        {
            TestSession session (*this);
            session.open (speakers, loopback, { 0 }, { 0, 1 }, 128);

            session.daemon.setMetadata ("settings", "clock.force-quantum", "1024");
            expectEventually ([&] { return session.callback.preparedSize == 1024 && session.callback.lastSize == 1024; });
            expect (session.device->getAvailableBufferSizes() == Array<int> { 1024 });

            session.daemon.setMetadata ("settings", "clock.force-quantum", "0");
            expectEventually ([&] { return session.callback.preparedSize == 128; });

            // Shorter blocks are covered by the size that was announced, so they shouldn't interrupt anything.
            const int numStarts = session.callback.numStarts;
            session.daemon.setMetadata ("settings", "clock.force-quantum", "32");
            expectEventually ([&] { return session.callback.lastSize == 32; });
            dispatchMessagesFor (300);
            expectEquals (session.callback.numStarts.load(), numStarts);
            expectEquals (session.device->getCurrentBufferSizeSamples(), 128);
            session.daemon.setMetadata ("settings", "clock.force-quantum", "0");

            session.daemon.setMetadata ("settings", "clock.force-rate", "44100");
            expectEventually ([&] { return approximatelyEqual (session.callback.preparedRate.load(), 44100.0); });
            expectEquals (session.device->getCurrentSampleRate(), 44100.0);

            expect (! session.callback.oversized, "a block was larger than the size that was announced");
        }

        beginTest ("A device that is plugged in again is reconnected");
        {
            TestSession session (*this);
            session.daemon.plugInMicrophone();
            session.waitForMicrophone();
            session.open (speakers, "Test Mic", { 0 }, { 0, 1 }, 128);
            expectEquals (session.daemon.countLinks(), 3);

            session.daemon.unplugMicrophone();
            expectEventually ([&] { return session.daemon.countLinks() == 2; });

            const int numBlocks = session.callback.numBlocks;
            expectEventually ([&] { return session.callback.numBlocks > numBlocks + 10; });

            session.daemon.plugInMicrophone();
            expectEventually ([&] { return session.daemon.countLinks() == 3; });
        }

        beginTest ("The buffer size is only forced on cards that would otherwise ignore it");
        {
            TestSession session (*this);

            const auto getForcedSize = [&]
            {
                const auto objects = JSON::parse (session.daemon.run ({ "pw-dump" }));

                if (const auto* array = objects.getArray())
                {
                    for (const auto& object : *array)
                    {
                        const auto props = object["info"]["props"];

                        if (props["node.name"].toString() == getClientName())
                            return (int) props["node.force-quantum"];
                    }
                }

                return -1;
            };

            session.open (speakers, loopback, { 0 }, { 0, 1 }, 64);
            expectEquals (getForcedSize(), 0);

            session.daemon.plugInMicrophone ({ { "api.alsa.disable-tsched", "true" } });
            session.waitForMicrophone();
            session.open (speakers, "Test Mic", { 0 }, { 0, 1 }, 64);
            expectEquals (getForcedSize(), 64);

            // A card like this may use a smaller size than was requested, which must be visible.
            session.daemon.setMetadata ("settings", "clock.force-quantum", "32");
            expectEventually ([&] { return session.device->getCurrentBufferSizeSamples() == 32; });
        }

        beginTest ("Links that the user has removed aren't restored");
        {
            TestSession session (*this);
            session.open (speakers, loopback, { 0 }, { 0, 1 }, 128);
            expectEquals (session.daemon.countLinks(), 3);

            session.daemon.run ({ "pw-link", "-d", getClientName() + ":output_2", "test.sink:playback_FR" });
            expectEventually ([&] { return session.daemon.countLinks() == 2; });

            // Any change to the graph makes the device check its links.
            session.daemon.plugInMicrophone();
            session.waitForMicrophone();
            dispatchMessagesFor (500);
            expectEquals (session.daemon.countLinks(), 2);
        }

        beginTest ("The devices come back after PipeWire has been restarted");
        {
            TestSession session (*this);
            session.open (speakers, loopback, { 0 }, { 0, 1 }, 128);

            session.daemon.stop();
            expectEventually ([&] { return session.type.getDeviceNames (false).isEmpty(); });
            expect (session.device->open (makeMask ({ 0 }), makeMask ({ 0, 1 }), 48000.0, 128).isNotEmpty());
            session.device.reset();

            session.daemon.start();
            expectEventually ([&] { return session.type.getDeviceNames (false).size() == 2; });
            session.open (speakers, loopback, { 0 }, { 0, 1 }, 128);
            expectEventually ([&] { return session.callback.numBlocks > 20; });
        }

        beginTest ("AudioDeviceManager uses the default devices, and another one if the output disappears");
        {
            TestDaemon daemon;
            daemon.setMetadata ("default", "default.audio.sink", "{ \"name\": \"test.sink\" }");

            AudioDeviceManager manager;
            manager.addAudioDeviceType (std::make_unique<PipeWireAudioIODeviceType> (daemon.getSocketPath()));
            expectEquals (manager.initialise (2, 2, nullptr, true), String());

            auto* device = manager.getCurrentAudioDevice();
            expect (device != nullptr && device->getName() == speakers);
            expectEquals (manager.getAudioDeviceSetup().inputDeviceName, String (loopback));

            auto setup = manager.getAudioDeviceSetup();
            setup.bufferSize = 128;
            expectEquals (manager.setAudioDeviceSetup (setup, true), String());

            daemon.run ({ "pw-cli", "destroy", "test.sink" });
            expectEventually ([&]
            {
                auto* current = manager.getCurrentAudioDevice();
                return current != nullptr && current->isOpen() && current->getName() == loopback;
            });
        }
    }

private:
    static constexpr auto loopback = "Loopback Interface";
    static constexpr auto speakers = "Test Speakers";

    static void dispatchMessagesFor (int milliseconds)
    {
        dispatchMessagesUntil ([] { return false; }, milliseconds);
    }

    static bool dispatchMessagesUntil (const std::function<bool()>& condition, int timeoutMs = 5000)
    {
        const auto start = Time::getMillisecondCounter();

        while (! condition())
        {
            if (Time::getMillisecondCounter() - start > (uint32) timeoutMs)
                return false;

            while (detail::dispatchNextMessageOnSystemQueue (true)) {}

            Thread::sleep (2);
        }

        return true;
    }

    void expectEventually (const std::function<bool()>& condition)
    {
        expect (dispatchMessagesUntil (condition), "timed out");
    }

    static BigInteger makeMask (std::initializer_list<int> channels)
    {
        BigInteger mask;

        for (const auto channel : channels)
            mask.setBit (channel);

        return mask;
    }

    // Sends a different constant to each output, and keeps track of what it's called with.
    struct TestCallback final : public AudioIODeviceCallback
    {
        void audioDeviceIOCallbackWithContext (const float* const* inputs, int numInputChannels,
                                               float* const* outputs, int numOutputChannels,
                                               int numSamples, const AudioIODeviceCallbackContext&) override
        {
            if (numInputChannels > 0)
                firstInput = inputs[0][numSamples - 1];

            for (int i = 0; i < numOutputChannels; ++i)
                FloatVectorOperations::fill (outputs[i], 0.1f * (float) (i + 1), numSamples);

            if (numSamples > preparedSize)
                oversized = true;

            numInputs = numInputChannels;
            numOutputs = numOutputChannels;
            lastSize = numSamples;
            ++numBlocks;
        }

        void audioDeviceAboutToStart (AudioIODevice* device) override
        {
            preparedSize = device->getCurrentBufferSizeSamples();
            preparedRate = device->getCurrentSampleRate();
            ++numStarts;
        }

        void audioDeviceStopped() override {}

        std::atomic<float> firstInput { 0.0f };
        std::atomic<double> preparedRate { 0.0 };
        std::atomic<int> numInputs { 0 }, numOutputs { 0 }, preparedSize { 0 }, lastSize { 0 }, numBlocks { 0 }, numStarts { 0 };
        std::atomic<bool> oversized { false };
    };

    struct TestSession
    {
        explicit TestSession (PipeWireTests& t) : test (t)
        {
            test.expectEventually ([&]
            {
                type.scanForDevices();
                return type.getDeviceNames (false).size() == 2;
            });
        }

        void waitForMicrophone()
        {
            test.expectEventually ([&]
            {
                type.scanForDevices();
                return type.getDeviceNames (true).contains ("Test Mic");
            });
        }

        void open (const String& output, const String& input,
                   std::initializer_list<int> inputChannels, std::initializer_list<int> outputChannels,
                   int bufferSize)
        {
            device.reset (type.createDevice (output, input));
            test.expect (device != nullptr);

            if (device == nullptr)
                return;

            test.expectEquals (device->open (makeMask (inputChannels), makeMask (outputChannels), 48000.0, bufferSize), String());
            device->start (&callback);
        }

        PipeWireTests& test;
        TestDaemon daemon;
        PipeWireAudioIODeviceType type { daemon.getSocketPath() };
        TestCallback callback;
        std::unique_ptr<AudioIODevice> device;
    };
};

static PipeWireTests pipeWireTests;

} // namespace juce::PipeWireClasses
