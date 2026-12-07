// ScanTest: headless end-to-end check of DAW detection, scanning, and FL Studio .fst parsing/export.
// Usage: ScanTest [--full] [--folder "C:\path"] [--test-fst "C:\path\preset.fst" [--instantiate]] [--test-export "C:\path\preset.fst"]
#include <JuceHeader.h>
#include "../Scan/PluginScanManager.h"
#include "../Chain/FlStudioFstParser.h"
#include "../Chain/DawExport.h"
#include "../Chain/ShareClient.h"
#include "../Core/PresetDatabase.h"

namespace
{
juce::String normalizeName(juce::String s)
{
    s = s.toLowerCase();
    for (;;)
    {
        const int open = s.lastIndexOfChar('(');
        if (open <= 0) break;
        const int close = s.indexOfChar(open, ')');
        if (close < 0) break;
        const auto inner = s.substring(open + 1, close).trim();
        if (inner == "x64" || inner == "x86" || inner == "vst3" || inner == "vst" || inner == "mono" || inner == "stereo")
            s = (s.substring(0, open) + s.substring(close + 1)).trim();
        else
            break;
    }
    return s.removeCharacters(" _-").trim();
}

bool resolveFromList(const juce::KnownPluginList& list, const flstudio::FstPluginEntry& entry, juce::PluginDescription& out)
{
    const auto types = list.getTypes();
    if (entry.juceUniqueId != 0)
        for (const auto& t : types)
            if (t.pluginFormatName == "VST3" && t.uniqueId == entry.juceUniqueId) { out = t; return true; }

    if (entry.filePath.isNotEmpty())
    {
        const auto leaf = juce::File(entry.filePath).getFileNameWithoutExtension().toLowerCase();
        std::vector<juce::PluginDescription> matches;
        for (const auto& t : types)
            if (t.pluginFormatName == "VST3" && juce::File(t.fileOrIdentifier).getFileNameWithoutExtension().toLowerCase() == leaf)
                matches.push_back(t);
        if (matches.size() == 1) { out = matches.front(); return true; }
    }

    const auto nPlugin = normalizeName(entry.pluginName);
    const auto nSlot = normalizeName(entry.slotName);
    for (const auto& t : types)
    {
        if (t.pluginFormatName != "VST3") continue;
        const auto tn = normalizeName(t.name);
        if ((nPlugin.isNotEmpty() && tn == nPlugin) || (nSlot.isNotEmpty() && tn == nSlot))
        { out = t; return true; }
    }
    return false;
}

int runFstTest(const juce::String& fstPath, bool instantiate)
{
    juce::AudioPluginFormatManager fm;
    fm.addDefaultFormats();
    juce::KnownPluginList list;
    PluginScanManager mgr(fm, list);
    mgr.loadSettings();

    const juce::File file(fstPath);
    const auto parsed = flstudio::parseFstFile(file);
    printf("file: %s\n", file.getFullPathName().toRawUTF8());
    printf("valid: %s  mixerTrack: %s  trackName: \"%s\"  plugins: %d  skipped: %d\n",
           parsed.valid ? "true" : "false",
           parsed.isMixerTrack ? "true" : "false",
           parsed.trackName.toRawUTF8(),
           (int)parsed.plugins.size(),
           parsed.skipped.size());
    if (parsed.error.isNotEmpty())
        printf("error: %s\n", parsed.error.toRawUTF8());
    for (const auto& s : parsed.skipped)
        printf("  SKIP: %s\n", s.toRawUTF8());
    if (!parsed.valid)
        return 2;

    juce::AudioProcessorGraph testGraph;
    testGraph.setPlayConfigDetails(2, 2, 48000.0, 512);
    testGraph.prepareToPlay(48000.0, 512);
    auto graphIn = testGraph.addNode(std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor>(
        juce::AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode), juce::AudioProcessorGraph::NodeID(10));
    auto graphOut = testGraph.addNode(std::make_unique<juce::AudioProcessorGraph::AudioGraphIOProcessor>(
        juce::AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode), juce::AudioProcessorGraph::NodeID(20));
    std::vector<juce::AudioProcessorGraph::NodeID> graphChainIds;

    int resolvedCount = 0;
    for (size_t i = 0; i < parsed.plugins.size(); ++i)
    {
        const auto& e = parsed.plugins[i];
        juce::MemoryBlock stateBytes;
        if (e.stateBase64.isNotEmpty())
        {
            juce::MemoryOutputStream mos;
            if (juce::Base64::convertFromBase64(mos, e.stateBase64))
                stateBytes.append(mos.getData(), mos.getDataSize());
        }

        juce::PluginDescription desc;
        const bool resolved = !e.isFlNative && resolveFromList(list, e, desc);
        if (resolved || e.isFlNative) ++resolvedCount;

        printf("  [%d] slot=\"%s\" plugin=\"%s\" flNative=%s vst2=%s bypass=%s uid=%08x stateBytes=%d -> %s (%s)\n",
               (int)i,
               e.slotName.toRawUTF8(),
               e.pluginName.toRawUTF8(),
               e.isFlNative ? "true" : "false",
               e.isVst2 ? "true" : "false",
               e.bypass ? "true" : "false",
               (unsigned)e.juceUniqueId,
               (int)stateBytes.getSize(),
               e.isFlNative ? "FL STUDIO ONLY (preserved for .fst)" : (resolved ? desc.name.toRawUTF8() : "NOT FOUND"),
               resolved ? desc.fileOrIdentifier.toRawUTF8() : "");

        if (instantiate && resolved)
        {
            juce::String err;
            auto inst = fm.createPluginInstance(desc, 48000.0, 512, err);
            if (!inst)
            {
                printf("      INSTANTIATE FAIL: %s\n", err.toRawUTF8());
                return 3;
            }
            inst->enableAllBuses();
            if (auto* bIn = inst->getBus(true, 0)) bIn->enable(true);
            if (auto* bOut = inst->getBus(false, 0)) bOut->enable(true);
            if (stateBytes.getSize() > 0)
                inst->setStateInformation(stateBytes.getData(), (int)stateBytes.getSize());
            juce::MemoryBlock verify;
            inst->getStateInformation(verify);
            printf("      INSTANTIATE OK: in=%d out=%d applied %d bytes, read back %d bytes\n",
                   inst->getTotalNumInputChannels(), inst->getTotalNumOutputChannels(),
                   (int)stateBytes.getSize(), (int)verify.getSize());

            auto node = testGraph.addNode(std::move(inst), juce::AudioProcessorGraph::NodeID((uint32_t)(100 + i)));
            if (node != nullptr)
            {
                node->setBypassed(e.bypass);
                if (stateBytes.getSize() > 0)
                    node->getProcessor()->setStateInformation(stateBytes.getData(), (int)stateBytes.getSize());
                graphChainIds.push_back(node->nodeID);
            }
        }
    }

    if (instantiate && !graphChainIds.empty() && graphIn != nullptr && graphOut != nullptr)
    {
        auto getOutChans = [&](juce::AudioProcessorGraph::NodeID id) -> int {
            if (id == graphIn->nodeID) return 2;
            if (auto* n = testGraph.getNodeForId(id))
                if (auto* p = n->getProcessor())
                    return p->getBusCount(false) > 0 ? juce::jmax(1, p->getChannelCountOfBus(false, 0))
                                                     : juce::jmax(1, p->getTotalNumOutputChannels());
            return 2;
        };
        auto getInChans = [&](juce::AudioProcessorGraph::NodeID id) -> int {
            if (id == graphOut->nodeID) return 2;
            if (auto* n = testGraph.getNodeForId(id))
                if (auto* p = n->getProcessor())
                    return p->getBusCount(true) > 0 ? juce::jmax(1, p->getChannelCountOfBus(true, 0))
                                                    : juce::jmax(1, p->getTotalNumInputChannels());
            return 2;
        };
        auto connectPair = [&](juce::AudioProcessorGraph::NodeID src, juce::AudioProcessorGraph::NodeID dst) {
            const int srcOuts = getOutChans(src);
            const int dstIns  = getInChans(dst);
            testGraph.addConnection({ { src, 0 }, { dst, 0 } }, juce::AudioProcessorGraph::UpdateKind::none);
            if (dstIns >= 2)
                testGraph.addConnection({ { src, srcOuts >= 2 ? 1 : 0 }, { dst, 1 } }, juce::AudioProcessorGraph::UpdateKind::none);
        };
        connectPair(graphIn->nodeID, graphChainIds.front());
        for (size_t i = 0; i + 1 < graphChainIds.size(); ++i)
            connectPair(graphChainIds[i], graphChainIds[i + 1]);
        connectPair(graphChainIds.back(), graphOut->nodeID);
        testGraph.rebuild();

        juce::AudioBuffer<float> audioBuf(2, 512);
        juce::MidiBuffer midiBuf;
        double sumSqL = 0.0, sumSqR = 0.0;
        double phase = 0.0;
        const double phaseInc = 2.0 * juce::MathConstants<double>::pi * 440.0 / 48000.0;
        for (int blk = 0; blk < 30; ++blk)
        {
            for (int s = 0; s < 512; ++s)
            {
                const float val = 0.25f * static_cast<float>(std::sin(phase));
                phase += phaseInc;
                audioBuf.setSample(0, s, val);
                audioBuf.setSample(1, s, val);
            }
            midiBuf.clear();
            testGraph.processBlock(audioBuf, midiBuf);
            if (blk >= 10)
            {
                for (int s = 0; s < 512; ++s)
                {
                    const float l = audioBuf.getSample(0, s);
                    const float r = audioBuf.getSample(1, s);
                    sumSqL += static_cast<double>(l) * l;
                    sumSqR += static_cast<double>(r) * r;
                }
            }
        }
        const float rmsL = static_cast<float>(std::sqrt(sumSqL / (20.0 * 512.0)));
        const float rmsR = static_cast<float>(std::sqrt(sumSqR / (20.0 * 512.0)));
        printf("  GRAPH AUDIO RMS: L=%.4f R=%.4f (connections=%d)\n",
               rmsL, rmsR, (int)testGraph.getConnections().size());
        if (rmsL < 0.0001f || rmsR < 0.0001f)
            return 4;
    }

    return (parsed.plugins.empty() && parsed.skipped.isEmpty()) ? 1 : (resolvedCount == 0 && !parsed.plugins.empty() ? 1 : 0);
}

int runExportRoundtripTest(const juce::String& inputPath)
{
    juce::AudioPluginFormatManager fm;
    fm.addDefaultFormats();
    juce::KnownPluginList list;
    PluginScanManager mgr(fm, list);
    mgr.loadSettings();

    const juce::File inFile(inputPath);
    juce::var patchVar;
    int expectedVst3 = 0;
    int expectedFl = 0;

    if (inFile.hasFileExtension(".patchlink;.json"))
    {
        patchVar = juce::JSON::parse(inFile.loadFileAsString());
        if (auto* o = patchVar.getDynamicObject())
            if (auto* nodesArr = o->getProperty("nodes").getArray())
                for (const auto& n : *nodesArr)
                {
                    const auto info = dawexport::detail::extractNodeInfo(n);
                    if (info.isFlNative)
                        ++expectedFl;
                    else if (info.format.isEmpty() || info.format.equalsIgnoreCase("VST3"))
                    {
                        ++expectedVst3;
                        ++expectedFl;
                    }
                }
    }
    else
    {
        auto parsed = flstudio::parseAnyDawFile(inFile);
        dawexport::enrichParsedFstFromCache(parsed);
        if (!parsed.valid || parsed.plugins.empty())
        {
            printf("EXPORT TEST FAIL: could not parse input %s (%s)\n",
                   inputPath.toRawUTF8(), parsed.error.toRawUTF8());
            return 2;
        }
        patchVar = flstudio::parsedFstToPatchVar(parsed, &list);
        for (const auto& p : parsed.plugins)
        {
            if (p.isFlNative)
            {
                ++expectedFl;
            }
            else if (!p.isVst2)
            {
                ++expectedVst3;
                ++expectedFl;
            }
        }
    }

    auto* root = patchVar.getDynamicObject();
    auto* arr = root ? root->getProperty("nodes").getArray() : nullptr;
    if (arr == nullptr || arr->isEmpty())
    {
        printf("EXPORT TEST FAIL: input produced empty nodes\n");
        return 3;
    }

    juce::String err;
    juce::MemoryBlock fstOut;
    if (!dawexport::buildFlStudioMixerTrackFst(patchVar, fstOut, err))
    {
        printf("EXPORT TEST FAIL: buildFlStudioMixerTrackFst: %s\n", err.toRawUTF8());
        return 4;
    }

    const auto reparsed = flstudio::parseFstData(fstOut.getData(), fstOut.getSize());
    const int expectedFst = juce::jmin(10, expectedFl);
    if (!reparsed.valid || (int)reparsed.plugins.size() != expectedFst)
    {
        printf("EXPORT TEST FAIL: FST roundtrip mismatch (got=%d expected=%d err=%s)\n",
               (int)reparsed.plugins.size(), expectedFst, reparsed.error.toRawUTF8());
        return 5;
    }
    printf("ROUNDTRIP FST OK: %d slot(s) (%d FL-native + %d VST3), trackName=\"%s\", %d bytes\n",
           (int)reparsed.plugins.size(), expectedFl - expectedVst3, expectedVst3,
           reparsed.trackName.toRawUTF8(), (int)fstOut.getSize());

    for (size_t i = 0; i < reparsed.plugins.size(); ++i)
    {
        const auto& rp = reparsed.plugins[i];
        if ((!rp.isFlNative && rp.tuidHex.length() != 32) || rp.stateBase64.isEmpty())
        {
            printf("EXPORT TEST FAIL: missing metadata or state on FST slot %d\n", (int)i);
            return 6;
        }
    }

    juce::MemoryBlock singleFst;
    if (!dawexport::buildFlStudioSingleFst(arr->getReference(0), singleFst, err))
    {
        printf("EXPORT TEST FAIL: single fst: %s\n", err.toRawUTF8());
        return 7;
    }
    const auto reparsedSingle = flstudio::parseFstData(singleFst.getData(), singleFst.getSize());
    if (!reparsedSingle.valid || reparsedSingle.plugins.size() != 1 || reparsedSingle.plugins[0].stateBase64.isEmpty())
    {
        printf("EXPORT TEST FAIL: single fst roundtrip failed\n");
        return 8;
    }
    printf("SINGLE FST OK: %s (%d bytes)\n", reparsedSingle.plugins[0].slotName.toRawUTF8(), (int)singleFst.getSize());

    if (expectedVst3 > 0)
    {
        int firstVst3Index = -1;
        for (int i = 0; i < arr->size(); ++i)
        {
            const auto info = dawexport::detail::extractNodeInfo(arr->getReference(i));
            if (!info.isFlNative && (info.format.isEmpty() || info.format.equalsIgnoreCase("VST3")))
            {
                firstVst3Index = i;
                break;
            }
        }
        // VST3 .vstpreset roundtrip
        juce::MemoryBlock vstPreset;
        if (firstVst3Index < 0
            || !dawexport::buildSteinbergVstPreset(arr->getReference(firstVst3Index), vstPreset, err)
            || vstPreset.getSize() < 48 || std::memcmp(vstPreset.getData(), "VST3", 4) != 0)
        {
            printf("EXPORT TEST FAIL: .vstpreset: %s\n", err.toRawUTF8());
            return 9;
        }
        const auto reparsedVp = flstudio::parseVstPresetData(vstPreset.getData(), vstPreset.getSize(), "Preset");
        if (!reparsedVp.valid || reparsedVp.plugins.size() != 1
            || reparsedVp.plugins[0].fuidHex.length() != 32 || reparsedVp.plugins[0].stateBase64.isEmpty())
        {
            printf("EXPORT TEST FAIL: .vstpreset roundtrip (%s)\n", reparsedVp.error.toRawUTF8());
            return 10;
        }
        printf("ROUNDTRIP VSTPRESET OK: fuid=%s stateB64=%d (%d bytes)\n",
               reparsedVp.plugins[0].fuidHex.toRawUTF8(), reparsedVp.plugins[0].stateBase64.length(), (int)vstPreset.getSize());

        // REAPER .RfxChain roundtrip
        juce::String rfx;
        if (!dawexport::buildReaperRfxChain(patchVar, rfx, err) || !rfx.contains("<VST \"VST3:"))
        {
            printf("EXPORT TEST FAIL: .RfxChain: %s\n", err.toRawUTF8());
            return 11;
        }
        const auto reparsedRfx = flstudio::parseReaperRfxChainData(rfx.toRawUTF8(), rfx.getNumBytesAsUTF8(), "ReaperChain");
        if (!reparsedRfx.valid || (int)reparsedRfx.plugins.size() != expectedVst3)
        {
            printf("EXPORT TEST FAIL: .RfxChain roundtrip got=%d expected=%d err=%s\n",
                   (int)reparsedRfx.plugins.size(), expectedVst3, reparsedRfx.error.toRawUTF8());
            return 12;
        }
        for (size_t i = 0; i < reparsedRfx.plugins.size(); ++i)
        {
            if (reparsedRfx.plugins[i].fuidHex.length() != 32 || reparsedRfx.plugins[i].stateBase64.isEmpty())
            {
                printf("EXPORT TEST FAIL: missing fuid or state in .RfxChain slot %d\n", (int)i);
                return 13;
            }
        }
        printf("ROUNDTRIP RFXCHAIN OK: %d plugins, %d chars\n", (int)reparsedRfx.plugins.size(), rfx.length());

        // Ableton Live .adg roundtrip (verify GZIP 0x1F 0x8B header + full XML decode)
        juce::MemoryBlock adgOut;
        if (!dawexport::buildAbletonAdgRack(patchVar, adgOut, err) || adgOut.getSize() < 20)
        {
            printf("EXPORT TEST FAIL: .adg: %s\n", err.toRawUTF8());
            return 14;
        }
        const auto* adgBytes = static_cast<const uint8_t*>(adgOut.getData());
        if (adgBytes[0] != 0x1f || adgBytes[1] != 0x8b)
        {
            printf("EXPORT TEST FAIL: .adg missing GZIP magic (got %02x %02x)\n", adgBytes[0], adgBytes[1]);
            return 15;
        }
        const auto reparsedAdg = flstudio::parseAbletonAdgData(adgOut.getData(), adgOut.getSize(), "AbletonRack");
        if (!reparsedAdg.valid || (int)reparsedAdg.plugins.size() != expectedVst3)
        {
            printf("EXPORT TEST FAIL: .adg roundtrip got=%d expected=%d err=%s\n",
                   (int)reparsedAdg.plugins.size(), expectedVst3, reparsedAdg.error.toRawUTF8());
            return 16;
        }
        for (size_t i = 0; i < reparsedAdg.plugins.size(); ++i)
        {
            if (reparsedAdg.plugins[i].fuidHex.length() != 32 || reparsedAdg.plugins[i].stateBase64.isEmpty())
            {
                printf("EXPORT TEST FAIL: missing fuid or state in .adg slot %d\n", (int)i);
                return 17;
            }
        }
        printf("ROUNDTRIP ABLETON ADG OK: %d plugins, %d gz bytes (magic 1f 8b)\n",
               (int)reparsedAdg.plugins.size(), (int)adgOut.getSize());
    }
    else
    {
        printf("NO VST3 SLOTS (FL-native only preset): skipping VST3-only DAW formats cleanly.\n");
    }

    for (auto fmt : { dawexport::TargetFormat::flStudioFst, dawexport::TargetFormat::reaperRfxChain,
                      dawexport::TargetFormat::abletonAdg, dawexport::TargetFormat::vstPreset })
    {
        if (expectedVst3 == 0 && fmt != dawexport::TargetFormat::flStudioFst)
            continue;
        const auto dragFiles = dawexport::prepareDragFiles(patchVar, fmt, err, -1);
        if (dragFiles.isEmpty() || !juce::File(dragFiles[0]).existsAsFile())
        {
            printf("EXPORT TEST FAIL: prepareDragFiles fmt=%d (%s)\n", (int)fmt, err.toRawUTF8());
            return 18;
        }
    }
    printf("ALL APPLICABLE DAW FORMAT PREPARE DRAG TESTS PASSED!\n");
    return 0;
}

int runFlNativeRoundtripSelfTest()
{
    const uint8_t compBytes[] = { 0x46, 0x51, 0x33, 0x43, 0x01, 0x02, 0x03, 0x04 };
    const uint8_t contBytes[] = { 0x46, 0x51, 0x33, 0x70, 0x05, 0x06, 0x07, 0x08 };
    const auto vstStateB64 = flstudio::packRawVst3ChunksToBase64(compBytes, sizeof(compBytes), contBytes, sizeof(contBytes));

    const uint8_t eqStateBytes[16] = { 1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16 };
    const auto eqStateB64 = juce::Base64::toBase64(eqStateBytes, sizeof(eqStateBytes));

    const uint8_t sgStateBytes[8] = { 0xAA, 0xBB, 0xCC, 0xDD, 0x11, 0x22, 0x33, 0x44 };
    const auto sgStateB64 = juce::Base64::toBase64(sgStateBytes, sizeof(sgStateBytes));

    uint8_t d4Raw[52] {};
    d4Raw[0] = 11;
    d4Raw[4] = 0;
    d4Raw[8] = 2;
    d4Raw[16] = 65; // 0x41
    const auto d4B64 = juce::Base64::toBase64(d4Raw, sizeof(d4Raw));

    juce::DynamicObject::Ptr root = new juce::DynamicObject();
    root->setProperty("app", "PatchLink");
    root->setProperty("chainFormat", 2);
    root->setProperty("sourceDaw", "FL Studio");
    root->setProperty("name", "Mixed FL Chain");

    juce::Array<juce::var> nodes;
    {
        juce::DynamicObject::Ptr no = new juce::DynamicObject();
        no->setProperty("uid", 100);
        no->setProperty("order", 0);
        no->setProperty("bypass", false);
        juce::DynamicObject::Ptr ids = new juce::DynamicObject();
        ids->setProperty("name", "FabFilter Pro-Q 3");
        ids->setProperty("manufacturer", "FabFilter");
        ids->setProperty("format", "VST3");
        ids->setProperty("fuidHex", "72C4DB717A4D459AB97E51745D84B39D");
        no->setProperty("ids", juce::var(ids.get()));
        no->setProperty("stateBase64", vstStateB64);
        nodes.add(juce::var(no.get()));
    }
    {
        juce::DynamicObject::Ptr no = new juce::DynamicObject();
        no->setProperty("uid", 101);
        no->setProperty("order", 1);
        no->setProperty("bypass", false);
        juce::DynamicObject::Ptr ids = new juce::DynamicObject();
        ids->setProperty("name", "Parametric EQ 2");
        ids->setProperty("manufacturer", "Image-Line");
        ids->setProperty("format", "FLNative");
        ids->setProperty("fileOrId", "Fruity Parametric EQ 2");
        ids->setProperty("flPluginName", "Fruity Parametric EQ 2");
        ids->setProperty("flD4Base64", d4B64);
        no->setProperty("ids", juce::var(ids.get()));
        no->setProperty("stateBase64", eqStateB64);
        nodes.add(juce::var(no.get()));
    }
    {
        juce::DynamicObject::Ptr no = new juce::DynamicObject();
        no->setProperty("uid", 102);
        no->setProperty("order", 2);
        no->setProperty("bypass", true);
        juce::DynamicObject::Ptr ids = new juce::DynamicObject();
        ids->setProperty("name", "Soundgoodizer");
        ids->setProperty("manufacturer", "Image-Line");
        ids->setProperty("format", "FLNative");
        ids->setProperty("fileOrId", "Soundgoodizer");
        ids->setProperty("flPluginName", "Soundgoodizer");
        no->setProperty("ids", juce::var(ids.get()));
        no->setProperty("stateBase64", sgStateB64);
        nodes.add(juce::var(no.get()));
    }
    root->setProperty("nodes", nodes);
    const juce::var patchVar(root.get());

    juce::String err;
    juce::MemoryBlock fstOut;
    if (!dawexport::buildFlStudioMixerTrackFst(patchVar, fstOut, err))
    {
        printf("FL SELF-TEST FAIL: buildFlStudioMixerTrackFst: %s\n", err.toRawUTF8());
        return 41;
    }

    const auto reparsed = flstudio::parseFstData(fstOut.getData(), fstOut.getSize());
    if (!reparsed.valid || reparsed.plugins.size() != 3)
    {
        printf("FL SELF-TEST FAIL: reparsed count=%d err=%s\n", (int)reparsed.plugins.size(), reparsed.error.toRawUTF8());
        return 42;
    }
    if (reparsed.plugins[0].isFlNative || !reparsed.plugins[1].isFlNative || !reparsed.plugins[2].isFlNative)
    {
        printf("FL SELF-TEST FAIL: isFlNative flags mismatch\n");
        return 43;
    }
    if (reparsed.plugins[1].pluginName != "Fruity Parametric EQ 2"
        || reparsed.plugins[1].stateBase64 != eqStateB64
        || reparsed.plugins[1].bypass
        || reparsed.plugins[1].flD4Base64.isEmpty())
    {
        printf("FL SELF-TEST FAIL: slot 1 FLNative roundtrip mismatch (%s)\n", reparsed.plugins[1].pluginName.toRawUTF8());
        return 44;
    }
    if (reparsed.plugins[2].pluginName != "Soundgoodizer"
        || reparsed.plugins[2].stateBase64 != sgStateB64
        || !reparsed.plugins[2].bypass)
    {
        printf("FL SELF-TEST FAIL: slot 2 bypassed FLNative roundtrip mismatch\n");
        return 45;
    }

    juce::MemoryBlock singleFst;
    if (!dawexport::buildFlStudioSingleFst(nodes.getReference(1), singleFst, err))
    {
        printf("FL SELF-TEST FAIL: single FLNative fst: %s\n", err.toRawUTF8());
        return 46;
    }
    const auto reparsedSingle = flstudio::parseFstData(singleFst.getData(), singleFst.getSize());
    if (!reparsedSingle.valid || reparsedSingle.plugins.size() != 1
        || !reparsedSingle.plugins[0].isFlNative
        || reparsedSingle.plugins[0].pluginName != "Fruity Parametric EQ 2"
        || reparsedSingle.plugins[0].stateBase64 != eqStateB64)
    {
        printf("FL SELF-TEST FAIL: single FLNative roundtrip mismatch\n");
        return 47;
    }

    // Verify VST3-only exports (Ableton .adg, REAPER .RfxChain) cleanly filter out FLNative nodes
    juce::MemoryBlock adgOut;
    if (!dawexport::buildAbletonAdgRack(patchVar, adgOut, err))
    {
        printf("FL SELF-TEST FAIL: mixed adg export: %s\n", err.toRawUTF8());
        return 48;
    }
    const auto reparsedAdg = flstudio::parseAbletonAdgData(adgOut.getData(), adgOut.getSize(), "Rack");
    if (!reparsedAdg.valid || reparsedAdg.plugins.size() != 1)
    {
        printf("FL SELF-TEST FAIL: adg should contain only the 1 VST3 plugin (got %d)\n", (int)reparsedAdg.plugins.size());
        return 49;
    }

    // Verify FL-native-only patch gives clear FL-only error for Ableton/REAPER
    juce::DynamicObject::Ptr flOnlyRoot = new juce::DynamicObject();
    juce::Array<juce::var> flOnlyNodes;
    flOnlyNodes.add(nodes.getReference(1));
    flOnlyRoot->setProperty("nodes", flOnlyNodes);
    juce::MemoryBlock shouldFail;
    if (dawexport::buildAbletonAdgRack(juce::var(flOnlyRoot.get()), shouldFail, err) || !err.containsIgnoreCase("FL Studio"))
    {
        printf("FL SELF-TEST FAIL: expected FL Studio message on FL-only adg export\n");
        return 50;
    }

    printf("FL NATIVE ROUNDTRIP SELF-TEST PASSED!\n");
    return 0;
}

int runPresetDbAndCatalogTest()
{
    const auto tmpRoot = juce::File::getSpecialLocation(juce::File::tempDirectory)
                             .getChildFile("PatchLink_PresetDbTest_" + juce::String(juce::Time::getMillisecondCounter()));
    tmpRoot.deleteRecursively();

    auto makeMockPatch = [](const juce::String& name, std::initializer_list<const char*> pluginNames) {
        juce::DynamicObject::Ptr root = new juce::DynamicObject();
        root->setProperty("app", "PatchLink");
        root->setProperty("chainFormat", 2);
        root->setProperty("name", name);
        juce::Array<juce::var> nodes;
        int idx = 0;
        for (const char* pn : pluginNames)
        {
            juce::DynamicObject::Ptr no = new juce::DynamicObject();
            no->setProperty("uid", 100 + idx++);
            juce::DynamicObject::Ptr ids = new juce::DynamicObject();
            ids->setProperty("name", juce::String(pn));
            ids->setProperty("format", "VST3");
            no->setProperty("ids", juce::var(ids.get()));
            nodes.add(juce::var(no.get()));
        }
        root->setProperty("nodes", nodes);
        return juce::var(root.get());
    };

    {
        patchdb::PresetDatabase db(tmpRoot);
        db.load();
        if (db.getFolders().size() < 5)
        {
            printf("DB TEST FAIL: default folders missing\n");
            tmpRoot.deleteRecursively();
            return 21;
        }
        if (!db.addFolder("Drill Vocals"))
        {
            printf("DB TEST FAIL: addFolder failed\n");
            tmpRoot.deleteRecursively();
            return 22;
        }

        patchdb::LocalPreset m1;
        m1.title = "Lead Rap";
        m1.folder = "Drill Vocals";
        m1.author = "leve";
        m1.tags.add("#rap");
        const auto id1 = db.savePreset(makeMockPatch("Lead Rap", { "FabFilter Pro-Q 3" }), std::move(m1));

        patchdb::LocalPreset m2;
        m2.title = "Warm Master";
        m2.folder = "Mix Bus & Master";
        m2.author = "leve";
        m2.tags.add("#master");
        m2.sourceCode = "TEST99";
        const auto id2 = db.savePreset(makeMockPatch("Warm Master", { "FabFilter Pro-L 2", "Ozone 10" }), std::move(m2));

        if (id1.isEmpty() || id2.isEmpty() || id1 == id2)
        {
            printf("DB TEST FAIL: savePreset returned invalid ids\n");
            tmpRoot.deleteRecursively();
            return 23;
        }

        patchdb::LocalQuery q1;
        q1.search = "rap pro-q";
        if (db.query(q1).size() != 1 || db.query(q1)[0].id != id1)
        {
            printf("DB TEST FAIL: search query failed\n");
            tmpRoot.deleteRecursively();
            return 24;
        }

        patchdb::LocalQuery q2;
        q2.folder = "Drill Vocals";
        if (db.query(q2).size() != 1)
        {
            printf("DB TEST FAIL: folder query failed\n");
            tmpRoot.deleteRecursively();
            return 25;
        }

        db.toggleFavorite(id2);
        patchdb::LocalQuery qFav;
        qFav.folder = "__FAV__";
        if (db.query(qFav).size() != 1 || db.query(qFav)[0].id != id2)
        {
            printf("DB TEST FAIL: favorite query failed\n");
            tmpRoot.deleteRecursively();
            return 26;
        }

        db.recordUse(id1);
        patchdb::LocalQuery qSort;
        qSort.sort = patchdb::LocalSort::mostUsed;
        if (db.query(qSort).size() != 2 || db.query(qSort)[0].id != id1)
        {
            printf("DB TEST FAIL: mostUsed sort failed\n");
            tmpRoot.deleteRecursively();
            return 27;
        }

        qSort.sort = patchdb::LocalSort::mostPlugins;
        if (db.query(qSort)[0].id != id2)
        {
            printf("DB TEST FAIL: mostPlugins sort failed\n");
            tmpRoot.deleteRecursively();
            return 28;
        }

        if (!db.renameFolder("Drill Vocals", "Rap Vocals") || db.countInFolder("Rap Vocals") != 1)
        {
            printf("DB TEST FAIL: renameFolder failed\n");
            tmpRoot.deleteRecursively();
            return 29;
        }

        if (!db.deleteFolder("Rap Vocals") || db.countInFolder("__UNSORTED__") != 1)
        {
            printf("DB TEST FAIL: deleteFolder failed\n");
            tmpRoot.deleteRecursively();
            return 30;
        }
    }

    // Verify persistence across reload
    {
        patchdb::PresetDatabase dbReload(tmpRoot);
        dbReload.load();
        if (dbReload.getAllPresets().size() != 2 || !dbReload.hasSourceCode("TEST99"))
        {
            printf("DB TEST FAIL: reload persistence check failed (count=%d)\n",
                   (int)dbReload.getAllPresets().size());
            tmpRoot.deleteRecursively();
            return 31;
        }
        juce::var loadedPatch;
        if (!dbReload.loadPresetPatch(dbReload.getAllPresets()[0].id, loadedPatch) || !loadedPatch.isObject())
        {
            printf("DB TEST FAIL: loadPresetPatch roundtrip failed\n");
            tmpRoot.deleteRecursively();
            return 32;
        }
    }
    tmpRoot.deleteRecursively();
    printf("LOCAL PRESET DB TESTS PASSED!\n");

    const int flRc = runFlNativeRoundtripSelfTest();
    if (flRc != 0)
        return flRc;

    const auto cat = ShareClient::fetchCatalog("https://gg.trenas.fr/patchdrop", {}, {}, {}, "newest", 20);
    if (!cat.ok || cat.presets.empty())
    {
        printf("ONLINE CATALOG TEST FAIL: ok=%d count=%d err=%s\n",
               cat.ok ? 1 : 0, (int)cat.presets.size(), cat.error.toRawUTF8());
        return 33;
    }
    printf("ONLINE CATALOG TEST PASSED: %d presets (allTotal=%d, popularTags=%d)\n",
           (int)cat.presets.size(), cat.allTotal, (int)cat.popularTags.size());
    return 0;
}
} // namespace

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    juce::ScopedJuceInitialiser_GUI lib;
    bool full = false;
    bool instantiate = false;
    bool testDb = false;
    juce::String singleFolder;
    juce::String testFstPath;
    juce::String testExportPath;
    for (int i = 1; i < argc; ++i)
    {
        if (juce::String(argv[i]) == "--full") full = true;
        if (juce::String(argv[i]) == "--instantiate") instantiate = true;
        if (juce::String(argv[i]) == "--test-db") testDb = true;
        if (juce::String(argv[i]) == "--folder" && i + 1 < argc) singleFolder = argv[++i];
        if (juce::String(argv[i]) == "--test-fst" && i + 1 < argc) testFstPath = argv[++i];
        if (juce::String(argv[i]) == "--test-export" && i + 1 < argc) testExportPath = argv[++i];
    }

    if (testDb)
        return runPresetDbAndCatalogTest();

    if (testExportPath.isNotEmpty())
        return runExportRoundtripTest(testExportPath);
    if (testFstPath.isNotEmpty())
        return runFstTest(testFstPath, instantiate);

    juce::AudioPluginFormatManager fm;
    fm.addDefaultFormats();
    printf("formats: %d\n", fm.getNumFormats());
    for (int i = 0; i < fm.getNumFormats(); ++i)
    {
        auto* f = fm.getFormat(i);
        printf("  [%s] defaults: %s\n", f->getName().toRawUTF8(),
               f->getDefaultLocationsToSearch().toString().toRawUTF8());
    }
    if (fm.getNumFormats() == 0) { printf("NO FORMATS - check JUCE_PLUGINHOST flags\n"); return 2; }

    juce::KnownPluginList list;
    PluginScanManager mgr(fm, list);
    mgr.loadSettings(); // pedal-file crash durability across runs
    mgr.buildDefaultSources();
    auto srcs = mgr.getSources();
    printf("sources: %d\n", (int)srcs.size());
    for (auto& s : srcs)
        printf("  %c %s  (%s)\n", s.enabled ? '+' : '-', s.path.toRawUTF8(), s.origin.toRawUTF8());
    printf("daw hits:\n");
    for (auto& h : daws::detectInstalledDaws())
        printf("  %s %s @ %s (%d folders)\n", h.name.toRawUTF8(), h.version.toRawUTF8(),
               h.installPath.toRawUTF8(), h.folders.size());

    if (singleFolder.isNotEmpty())
        mgr.setSources({ { singleFolder, "cli", true, true } });
    else if (!full && srcs.size() > 3)
    {
        std::vector<PluginScanManager::Source> cut(srcs.begin(), srcs.begin() + 3);
        mgr.setSources(cut);
    }

    juce::Time t0 = juce::Time::getCurrentTime();
    mgr.startScan(true);
    while (mgr.isScanning()) { printf("  ... %s\n", mgr.getCurrentFile().toRawUTF8()); juce::Thread::sleep(1000); }
    auto secs = (juce::Time::getCurrentTime() - t0).inSeconds();
    printf("scan done in %.0fs: %d types\n", secs, list.getNumTypes());
    int n = 0;
    for (auto& t : list.getTypes())
    {
        if (n++ >= 25) break;
        printf("  %s [%s] %s\n", t.name.toRawUTF8(), t.pluginFormatName.toRawUTF8(), t.version.toRawUTF8());
    }
    printf("failed: %d\n", mgr.getFailedFiles().size());
    for (auto f : mgr.getFailedFiles()) printf("  FAIL %s\n", f.toRawUTF8());
    printf("blacklisted: %d\n", list.getBlacklistedFiles().size());
    return list.getNumTypes() == 0 ? 1 : 0;
}
