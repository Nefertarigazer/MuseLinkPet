#include "muselink/common/json.h"
#include "muselink/common/crypto.h"
#include "muselink/common/fs_atomic.h"
#include <gtest/gtest.h>

using namespace muselink;
TEST(Common, StrictJsonRejectsDuplicateKeysAndNaN) {
    for(auto s:{R"({"a":1,"a":2})",R"([{"a":0,"\u0061":1}])","[1,]","NaN","Infinity","-Infinity",
                "1e400","01","1.",".1","true false","\"x\n\"","\"","\"\\\"","\"\xc0\x80\"",R"("\udc00")"})
        EXPECT_FALSE(ParseJsonStrict(s)) << s;
    EXPECT_EQ(ParseJsonStrict("[[0]]",1).status.code,"max_depth");
    EXPECT_TRUE(ParseJsonStrict("\xef\xbb\xbftrue").Take().IsBool());
    EXPECT_FALSE(ParseJsonStrict("true").Take().IsInt());
    EXPECT_TRUE(ParseJsonStrict("1e0").Take().IsDouble());
}
TEST(Common, CanonicalJsonMatchesPythonByteForByte) {
    auto j=ParseJsonStrict(R"({"表":[true,"\uD83D\uDE00","\u0001"],"z":{"b":-0.0,"a":1.00},"b":1e-7})").Take();
    EXPECT_EQ(j.DumpCanonical(),R"({"b":1e-07,"z":{"a":1.0,"b":-0.0},"表":[true,"😀","\u0001"]})");
}
TEST(Common, FixedIdentityTestVectors) {
    auto vectors=ParseJsonStrict(ReadFile(fs::u8path(MUSELINK_REPO_ROOT)/"spec/test-vectors/identity.json")).Take();
    auto key=Base64DecodeStrict(vectors.Get("key_b64").String(),32).Take();
    ASSERT_EQ(vectors.Get("cases").Items().size(),4u);
    for(const auto& row:vectors.Get("cases").Items()) {
        EXPECT_EQ(HmacSha256Base64(key,row.Get("domain").String(),row.Get("signed").String()),row.Get("sig_b64").String());
    }
    auto env=vectors.Get("envelope_example");
    EXPECT_TRUE(ConstantTimeEquals(HmacSha256Raw(key,"muselink-req-v3\n",env.Get("signed").String()),
            Base64DecodeStrict(env.Get("auth").Get("sig").String(),32).Take()));
    EXPECT_EQ(ParseJsonStrict(env.Get("signed").String()).Take().Get("req_id"),env.Get("req_id"));
    for(auto s:{"","====","abc","YQ\n=","a=b=","----","abcd="}) EXPECT_FALSE(Base64DecodeStrict(s));
    EXPECT_FALSE(Base64DecodeStrict("YQ==",2));
    EXPECT_EQ(Sha256Hex("abc"),"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}
TEST(Common, PrivateAtomicReplacementAndExclusiveLock) {
    auto dir=fs::temp_directory_path()/fs::u8path("MuseLink-路径-"+RandomHex(8).Take());
    fs::create_directory(dir);
    struct Temp { fs::path p; ~Temp(){std::error_code ec; fs::remove_all(p,ec);} } temp{dir};
    fs::permissions(dir,fs::perms::owner_all,fs::perm_options::replace);
    FileLock first(dir/"lock"),second(dir/"lock");
    ASSERT_TRUE(first.TryLock());
    EXPECT_FALSE(second.TryLock());
    auto file=dir/fs::u8path("密钥");
    ASSERT_TRUE(WriteFileAtomic(file,"old",true).ok);
    ASSERT_TRUE(WriteFileAtomic(file,"new",true).ok);
    EXPECT_EQ(ReadFile(file),"new");
    EXPECT_TRUE(EnforcePosixPrivateStore(dir).ok);
#ifndef _WIN32
    fs::permissions(file,fs::perms::others_read,fs::perm_options::add);
    EXPECT_FALSE(EnforcePosixPrivateStore(dir).ok);
#endif
}
TEST(Common, NtfsPathUnderSecurityCases) {
    for(auto path:{"D:/VB/out/x.zip","d:/vb/OUT/sub/x.zip","D:\\VB\\out\\x.zip","D:/VB/out","D:/VB/out/"})
        EXPECT_TRUE(PathUnder(path,"D:\\VB\\out\\")) << path;
    for(auto path:{"D:/VB/outside/x.zip","D:/VB/out/../evil/x","D:/VB/out/./x","//server/share/x",
          "//?/D:/VB/out/x","//./D:/VB/out/x","D:/VB/out/x:hidden","D:/VB/out./x","D:/VB/out /x",
          "D:/VB//out/x","VB/out/x","E:/VB/out/x","D:/VB","", "D:/VB/out//","D:/VB/out/x "})
        EXPECT_FALSE(PathUnder(path,"D:/VB/out")) << path;
    for(auto pair:{std::make_pair("D:/o/bın/x","D:/o/bin"),{"D:/o/ſetup/x","D:/o/setup"},
                   {"D:/o/Keys/x","D:/o/keys"},{"D:/STRASSE/x","D:/Straße"},{"D:/Strasse/x","D:/Straße"}})
        EXPECT_FALSE(PathUnder(pair.first,pair.second));
    EXPECT_TRUE(PathUnder("D:/Präs/x","d:/Präs"));
    EXPECT_TRUE(PathUnder("D:/OUT/Bin/x","D:/out/bin"));
}
