#include <sttnet.h>
#include "sttveil/protocol.h"
#include "sttveil/runtime_config.h"
#include "sttveil/security.h"
#include "sttveil/state_store.h"
#include "sttveil/upload_store.h"
#include <mysql/mysql.h>
#include <cctype>
#include <stdexcept>
#include <cstring>
#include <fstream>
#include <algorithm>
#include<sstream>
#include<vector>
#include<unordered_set>
#include<optional>
#include<filesystem>
#include<thread>
#include<memory>
#include<condition_variable>
#include<chrono>
using namespace std;
using namespace stt::file;
using namespace stt::network;
using namespace stt::system;
using namespace stt::data;
using namespace stt::time;

class SAConnection;
SAConnection* getConn();
void backPool(SAConnection *k);
void disconnectDB(SAConnection *con);
static vector<long> revokeAndCloseDeviceSessions(long userId,const string &deviceId,const string &reason);

static constexpr int SA_MySQL_Client = 0;

class SAString
{
public:
    SAString()=default;
    SAString(const std::string &s):v(s){}
    SAString(const char *s):v(s?s:""){}
    SAString(const char *s,size_t n):v(s?std::string(s,n):std::string()){}
    const char* GetMultiByteChars() const { return v.c_str(); }
    const std::string& str() const { return v; }
private:
    std::string v;
};

class SAException: public std::exception
{
public:
    SAException(long code,const std::string &msg):native(code),text(msg){}
    long ErrNativeCode() const { return native; }
    SAString ErrText() const { return SAString(text); }
    const char* what() const noexcept override { return text.c_str(); }
private:
    long native=0;
    std::string text;
};

class SAConnection
{
public:
    SAConnection()=default;
    ~SAConnection(){ Disconnect(); }

    void Connect(const std::string &conn,const std::string &user,const std::string &pass,int)
    {
        Disconnect();
        std::string host="127.0.0.1";
        unsigned int port=3306;
        std::string db=conn;

        auto at=conn.find('@');
        std::string hp=conn;
        if(at!=std::string::npos)
        {
            hp=conn.substr(0,at);
            db=conn.substr(at+1);
        }
        auto comma=hp.find(',');
        if(comma!=std::string::npos)
        {
            host=hp.substr(0,comma);
            try{ port=static_cast<unsigned int>(std::stoul(hp.substr(comma+1))); }
            catch(...) { throw SAException(0,"invalid db port"); }
        }
        else if(!hp.empty())
            host=hp;

        db_=mysql_init(nullptr);
        if(!db_) throw SAException(0,"mysql_init failed");

        mysql_options(db_, MYSQL_SET_CHARSET_NAME, "utf8mb4");

        if(!mysql_real_connect(db_,host.c_str(),user.c_str(),pass.c_str(),db.c_str(),port,nullptr,0))
        {
            std::string err=mysql_error(db_);
            long code=mysql_errno(db_);
            mysql_close(db_);
            db_=nullptr;
            throw SAException(code,err);
        }

        if(mysql_set_character_set(db_,"utf8mb4")!=0)
        {
            std::string err=mysql_error(db_);
            long code=mysql_errno(db_);
            mysql_close(db_);
            db_=nullptr;
            throw SAException(code,err);
        }

        connected_=true;
    }

    void Disconnect()
    {
        if(db_) mysql_close(db_);
        db_=nullptr;
        connected_=false;
    }

    bool isConnected() const { return connected_ && db_!=nullptr; }
    void setOption(const std::string&) {}
    MYSQL* raw() const { return db_; }

private:
    MYSQL *db_=nullptr;
    bool connected_=false;
};

struct SAParamValue
{
    enum Type{NONE,LONG_T,STRING_T} type=NONE;
    long long l=0;
    std::string s;
};

class SACommand;

class SAParamProxy
{
public:
    SAParamProxy(SACommand *owner,std::string key,SAParamValue::Type type):owner(owner),key(std::move(key)),type(type){}
    SAParamProxy& operator=(long v);
    SAParamProxy& operator=(int v){ return (*this)=static_cast<long>(v); }
    SAParamProxy& operator=(long long v){ return (*this)=static_cast<long>(v); }
    SAParamProxy& operator=(const std::string &v);
    SAParamProxy& operator=(const char *v);
private:
    SACommand *owner;
    std::string key;
    SAParamValue::Type type;
};

class SAParamAccessor
{
public:
    SAParamAccessor(SACommand *owner,std::string key):owner(owner),key(std::move(key)){}
    SAParamProxy setAsLong();
    SAParamProxy setAsString();
private:
    SACommand *owner;
    std::string key;
};

class SAFieldValue
{
public:
    SAFieldValue()=default;
    SAFieldValue(bool n,std::string v):is_null(n),val(std::move(v)){}
    SAString asString() const { return SAString(is_null?"":val); }
    long asLong() const
    {
        if(is_null || val.empty()) return 0;
        try{ return std::stol(val); }catch(...){ return 0; }
    }
    unsigned long asULong() const
    {
        if(is_null || val.empty()) return 0;
        try{ return std::stoul(val); }catch(...){ return 0; }
    }
private:
    bool is_null=true;
    std::string val;
};

class SACommand
{
public:
    SACommand(SAConnection *con,const std::string &sql):con_(con),sql_(sql){}
    ~SACommand(){ clearResult(); }

    SAParamAccessor Param(const std::string &k){ return SAParamAccessor(this,k); }
    SAParamAccessor Param(int k){ return SAParamAccessor(this,std::to_string(k)); }

    void setParam(const std::string &k,const SAParamValue &v){ params_[k]=v; }

    void Execute()
    {
        if(!con_ || !con_->raw()) throw SAException(0,"db not connected");
        clearResult();
        affected_=0;
        const std::string realSql=buildSQL();
        if(mysql_query(con_->raw(),realSql.c_str())!=0)
            throw SAException(mysql_errno(con_->raw()),mysql_error(con_->raw()));

        res_=mysql_store_result(con_->raw());
        if(!res_)
        {
            if(mysql_field_count(con_->raw())!=0)
                throw SAException(mysql_errno(con_->raw()),mysql_error(con_->raw()));
            affected_=static_cast<long long>(mysql_affected_rows(con_->raw()));
            return;
        }

        MYSQL_FIELD *fields=mysql_fetch_fields(res_);
        unsigned int n=mysql_num_fields(res_);
        fieldNames_.clear();
        nameToIndex_.clear();
        fieldNames_.reserve(n);
        for(unsigned int i=0;i<n;++i)
        {
            std::string fn=fields[i].name?fields[i].name:"";
            fieldNames_.push_back(fn);
            nameToIndex_[fn]=i;
        }
    }

    long RowsAffected() const
    {
        return static_cast<long>(affected_);
    }

    bool FetchNext()
    {
        if(!res_) return false;
        MYSQL_ROW row=mysql_fetch_row(res_);
        if(!row) return false;
        unsigned long *lens=mysql_fetch_lengths(res_);
        size_t n=fieldNames_.size();
        current_.assign(n,SAFieldValue());
        for(size_t i=0;i<n;++i)
        {
            if(!row[i]) current_[i]=SAFieldValue(true,"");
            else current_[i]=SAFieldValue(false,std::string(row[i],lens?lens[i]:std::strlen(row[i])));
        }
        return true;
    }

    SAFieldValue Field(int idx) const
    {
        if(idx<=0) return SAFieldValue();
        size_t i=static_cast<size_t>(idx-1);
        if(i>=current_.size()) return SAFieldValue();
        return current_[i];
    }

    SAFieldValue Field(const std::string &name) const
    {
        auto it=nameToIndex_.find(name);
        if(it==nameToIndex_.end()) return SAFieldValue();
        size_t i=it->second;
        if(i>=current_.size()) return SAFieldValue();
        return current_[i];
    }

private:
    friend class SAParamProxy;
    std::string escape(const std::string &s) const
    {
        std::string out;
        out.resize(s.size()*2+1);
        unsigned long n=mysql_real_escape_string(con_->raw(),out.data(),s.data(),s.size());
        out.resize(n);
        return out;
    }

    std::string buildSQL() const
    {
        std::string out;
        out.reserve(sql_.size()+64);
        bool inSingle=false;
        for(size_t i=0;i<sql_.size();++i)
        {
            char c=sql_[i];
            if(c=='\'' && (i==0 || sql_[i-1] != '\\'))
            {
                inSingle=!inSingle;
                out.push_back(c);
                continue;
            }
            if(!inSingle && c==':' && i+1<sql_.size())
            {
                size_t j=i+1;
                if(!(std::isalnum(static_cast<unsigned char>(sql_[j])) || sql_[j]=='_'))
                {
                    out.push_back(c);
                    continue;
                }
                while(j<sql_.size() && (std::isalnum(static_cast<unsigned char>(sql_[j])) || sql_[j]=='_')) ++j;
                std::string key=sql_.substr(i+1,j-(i+1));
                auto it=params_.find(key);
                if(it==params_.end())
                    throw SAException(0,"missing sql param: "+key);
                const SAParamValue &pv=it->second;
                if(pv.type==SAParamValue::LONG_T) out+=std::to_string(pv.l);
                else if(pv.type==SAParamValue::STRING_T) out+="'"+escape(pv.s)+"'";
                else out+="NULL";
                i=j-1;
                continue;
            }
            out.push_back(c);
        }
        return out;
    }

    void clearResult()
    {
        if(res_) mysql_free_result(res_);
        res_=nullptr;
        fieldNames_.clear();
        nameToIndex_.clear();
        current_.clear();
    }

    SAConnection *con_=nullptr;
    std::string sql_;
    std::unordered_map<std::string,SAParamValue> params_;
    MYSQL_RES *res_=nullptr;
    long long affected_=0;
    std::vector<std::string> fieldNames_;
    std::unordered_map<std::string,size_t> nameToIndex_;
    std::vector<SAFieldValue> current_;
};

inline SAParamProxy SAParamAccessor::setAsLong(){ return SAParamProxy(owner,key,SAParamValue::LONG_T); }
inline SAParamProxy SAParamAccessor::setAsString(){ return SAParamProxy(owner,key,SAParamValue::STRING_T); }

inline SAParamProxy& SAParamProxy::operator=(long v)
{
    SAParamValue pv;
    pv.type=type;
    pv.l=v;
    owner->setParam(key,pv);
    return *this;
}

inline SAParamProxy& SAParamProxy::operator=(const std::string &v)
{
    SAParamValue pv;
    pv.type=type;
    pv.s=v;
    owner->setParam(key,pv);
    return *this;
}

inline SAParamProxy& SAParamProxy::operator=(const char *v)
{
    return (*this)=std::string(v?v:"");
}


LogFile* lf = nullptr;
HttpServer* httpserver = nullptr;
WebSocketServer* wsserver = nullptr;
static atomic<bool> g_shutdownRequested(false);

using DBConfig = sttveil::DBConfig;
using AuthRuntimeConfig = sttveil::AuthRuntimeConfig;
using HttpRuntimeConfig = sttveil::HttpRuntimeConfig;
using WsRuntimeConfig = sttveil::WsRuntimeConfig;
using GroupInfo = sttveil::GroupInfo;
using userInf = sttveil::UserSession;
using Inf = sttveil::UserInfo;

DBConfig g_dbCfg;
AuthRuntimeConfig g_authCfg;
HttpRuntimeConfig g_httpCfg;
WsRuntimeConfig g_wsCfg;
sttveil::RuntimeState g_state;
unique_ptr<sttveil::ChunkUploadStore> g_uploadStore;

struct PendingLoginChallenge
{
    string username;
    string nonce;
    string verifier_base64;
    long expires_at_ms=0;
};
mutex g_loginChallengeMutex;
unordered_map<long,PendingLoginChallenge> g_loginChallenges;

struct PendingReauthChallenge
{
    long user_id=0;
    string username;
    string device_id;
    string purpose;
    string nonce;
    string password_kdf;
    long password_iterations=0;
    string password_salt;
    string verifier_base64;
    long expires_at_ms=0;
};
mutex g_reauthChallengeMutex;
unordered_map<string,PendingReauthChallenge> g_reauthChallenges;

static void clearReauthChallengesForUser(long userId)
{
    lock_guard<mutex> lock(g_reauthChallengeMutex);
    for(auto it=g_reauthChallenges.begin();it!=g_reauthChallenges.end();)
    {
        if(it->second.user_id==userId) it=g_reauthChallenges.erase(it);
        else ++it;
    }
}

static optional<PendingReauthChallenge> consumeReauthChallenge(
    const userInf &actor,const string &purpose,const string &nonce,const string &proof)
{
    PendingReauthChallenge challenge;
    {
        lock_guard<mutex> lock(g_reauthChallengeMutex);
        const auto now=static_cast<long>(sttveil::unixTimeMilliseconds());
        for(auto it=g_reauthChallenges.begin();it!=g_reauthChallenges.end();)
        {
            if(it->second.expires_at_ms<=now) it=g_reauthChallenges.erase(it);
            else ++it;
        }
        auto it=g_reauthChallenges.find(nonce);
        if(it==g_reauthChallenges.end()) return nullopt;
        challenge=it->second;
        g_reauthChallenges.erase(it);
    }
    if(challenge.expires_at_ms<static_cast<long>(sttveil::unixTimeMilliseconds()) ||
       challenge.user_id!=actor.id || challenge.device_id!=actor.device_id ||
       !sttveil::constantTimeEqual(challenge.username,actor.username) ||
       !sttveil::constantTimeEqual(challenge.purpose,purpose) ||
       !sttveil::constantTimeEqual(challenge.nonce,nonce) ||
       !sttveil::isBase64DecodedSize(proof,32)) return nullopt;
    const string message="STTVeil reauth proof v1\n"+challenge.username+"\n"+
        challenge.nonce+"\n"+challenge.device_id+"\n"+challenge.purpose;
    const string expected=sttveil::hmacSha256Base64(challenge.verifier_base64,message);
    if(expected.empty() || !sttveil::constantTimeEqual(expected,proof)) return nullopt;
    return challenge;
}

static void clearLoginChallenge(long fd)
{
    lock_guard<mutex> lock(g_loginChallengeMutex);
    g_loginChallenges.erase(fd);
}

static optional<PendingLoginChallenge> consumeLoginChallenge(long fd,const string &username,const string &nonce)
{
    lock_guard<mutex> lock(g_loginChallengeMutex);
    auto it=g_loginChallenges.find(fd);
    if(it==g_loginChallenges.end()) return nullopt;
    PendingLoginChallenge challenge=it->second;
    g_loginChallenges.erase(it);
    if(challenge.expires_at_ms<static_cast<long>(sttveil::unixTimeMilliseconds()) ||
       !sttveil::constantTimeEqual(challenge.username,username) ||
       !sttveil::constantTimeEqual(challenge.nonce,nonce)) return nullopt;
    return challenge;
}

auto &pop_test = g_state.readReceipts;
auto &latest_test = g_state.latestMessages;
auto &idToGroup = g_state.groupsById;
auto &groupMembers = g_state.groupMembers;
auto &userGroups = g_state.userGroups;
auto &idToInf = g_state.usersById;
auto &usernameToInf = g_state.usersByName;
auto &idToRelationship = g_state.relationships;

mutex conn_pool_mutex;
// Friend state is stored as one canonical row per unordered user pair.  The
// legacy route code performs read-modify-write transitions, so serialize the
// four mutation endpoints inside this single-server process to prevent mutual
// requests/accept/delete races.  A future multi-instance deployment should
// replace this with SELECT ... FOR UPDATE transactions or a normalized state
// machine service.
mutex g_friendMutationMutex;
condition_variable conn_pool_cv;
queue<SAConnection*> conn_pool;
atomic<int> connNum(0);
int connCreating=0; // guarded by conn_pool_mutex


Inf getInf(const string &username)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=usernameToInf.find(username);
    return ii==usernameToInf.end()?Inf{}:ii->second;
}

Inf getInf(const long &id)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=idToInf.find(id);
    return ii==idToInf.end()?Inf{}:ii->second;
}

userInf sessionValue(const long index)
{
    auto session=g_state.sessionSnapshot(index);
    return session.value_or(userInf{});
}

userInf requestUser(HttpRequestInformation &inf)
{
    auto it=inf.ctx.find("auth_session");
    if(it!=inf.ctx.end())
    {
        try { return any_cast<userInf>(it->second); }
        catch(const bad_any_cast &) {}
    }
    auto fdIt=inf.ctx.find("userinf_fd");
    if(fdIt!=inf.ctx.end())
    {
        try { return sessionValue(any_cast<long>(fdIt->second)); }
        catch(const bad_any_cast &) {}
    }
    return userInf{};
}

long getUserId(const string &username)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=usernameToInf.find(username);
    return ii==usernameToInf.end()?-1:ii->second.id;
}

int getRelationship(const long &id1,const long &id2)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=idToRelationship.find(id1);
    if(ii==idToRelationship.end()) return 0;
    auto jj=ii->second.find(id2);
    return jj==ii->second.end()?0:jj->second;
}

void deleteUser(const string &username)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=usernameToInf.find(username);
    if(ii==usernameToInf.end()) return;
    const long id=ii->second.id;
    usernameToInf.erase(ii);
    idToInf.erase(id);
    idToRelationship.erase(id);
    for(auto &entry:idToRelationship) entry.second.erase(id);

    // Remove memberships and groups owned by the deleted account from the
    // in-memory indexes as one atomic state transition.
    const auto ownedOrJoined=userGroups.find(id);
    if(ownedOrJoined!=userGroups.end())
    {
        const auto groupIds=ownedOrJoined->second;
        for(long groupId:groupIds)
        {
            auto groupIt=idToGroup.find(groupId);
            if(groupIt!=idToGroup.end() && groupIt->second.owner_id==id)
            {
                auto memberIt=groupMembers.find(groupId);
                if(memberIt!=groupMembers.end())
                {
                    for(long memberId:memberIt->second)
                    {
                        auto userGroupIt=userGroups.find(memberId);
                        if(userGroupIt!=userGroups.end())
                        {
                            userGroupIt->second.erase(groupId);
                            if(userGroupIt->second.empty()) userGroups.erase(userGroupIt);
                        }
                    }
                }
                groupMembers.erase(groupId);
                idToGroup.erase(groupId);
            }
            else
            {
                auto memberIt=groupMembers.find(groupId);
                if(memberIt!=groupMembers.end())
                {
                    memberIt->second.erase(id);
                    if(memberIt->second.empty()) groupMembers.erase(memberIt);
                }
            }
        }
        userGroups.erase(id);
    }

    pop_test.erase(id);
    latest_test.erase(id);
    for(auto &entry:pop_test) entry.second.erase(id);
    for(auto &entry:latest_test) entry.second.erase(id);
}

void changeUserAvatar(const string &username,const string &avatar_url)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=usernameToInf.find(username);
    if(ii==usernameToInf.end()) return;
    ii->second.avatar_url=avatar_url;
    auto jj=idToInf.find(ii->second.id);
    if(jj!=idToInf.end()) jj->second.avatar_url=avatar_url;
    for(auto &entry:g_state.sessions)
        if(entry.second.id==ii->second.id) entry.second.avatar_url=avatar_url;
}

void changeUsername(const string &oldName,const string &newName)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=usernameToInf.find(oldName);
    if(ii==usernameToInf.end() || newName.empty()) return;
    Inf updated=ii->second;
    updated.username=newName;
    usernameToInf.erase(ii);
    usernameToInf.insert_or_assign(newName,updated);
    auto jj=idToInf.find(updated.id);
    if(jj!=idToInf.end()) jj->second.username=newName;
    for(auto &entry:g_state.sessions)
        if(entry.second.id==updated.id) entry.second.username=newName;
}

void changeDisplayName(const long userId,const string &displayName)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto userIt=idToInf.find(userId);
    if(userIt!=idToInf.end())
    {
        userIt->second.display_name=displayName;
        auto nameIt=usernameToInf.find(userIt->second.username);
        if(nameIt!=usernameToInf.end()) nameIt->second.display_name=displayName;
    }
    for(auto &entry:g_state.sessions)
        if(entry.second.id==userId) entry.second.display_name=displayName;
}

void deleteRelationship(const long &id1,const long &id2)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto ii=idToRelationship.find(id1);
    if(ii!=idToRelationship.end()) ii->second.erase(id2);
    auto aa=idToRelationship.find(id2);
    if(aa!=idToRelationship.end()) aa->second.erase(id1);
}

void addRelationship(const long &id1,const long &id2)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    idToRelationship[id1].insert_or_assign(id2,1);
    idToRelationship[id2].insert_or_assign(id1,1);
}

void addUser(const string &username,const long &id,const string &avatar_url,const string &kty,const string &crv,const string &spki)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    Inf info{id,username,avatar_url,kty,crv,spki,username};
    usernameToInf.insert_or_assign(username,info);
    idToInf.insert_or_assign(id,info);
}

static optional<long> sessionIndexForBearer(const string &authorization)
{
    string token=authorization;
    while(!token.empty() && std::isspace(static_cast<unsigned char>(token.front()))) token.erase(token.begin());
    while(!token.empty() && std::isspace(static_cast<unsigned char>(token.back()))) token.pop_back();
    const string prefix="Bearer ";
    if(token.rfind(prefix,0)!=0 || token.size()<=prefix.size()) return nullopt;
    return g_state.indexForToken(token.substr(prefix.size()));
}

static bool canAccessEncryptedFile(long userId,const string &fileUrl)
{
    if(userId<=0 || !sttveil::isValidEncryptedFileUrl(fileUrl)) return false;
    if(g_uploadStore && g_uploadStore->ownerOwnsFile(userId,fileUrl)) return true;

    SAConnection *con=getConn();
    if(!con) return false;
    try
    {
        SACommand grant(con,
            "SELECT 1 FROM t_file_grant fg "
            "LEFT JOIN t_group_member gm ON fg.scope_type='group' "
            "AND gm.group_id=fg.scope_id AND gm.user_id=:group_user "
            "WHERE fg.file_url=:url AND ((fg.scope_type='user' AND fg.scope_id=:direct_user) "
            "OR (fg.scope_type='group' AND gm.user_id IS NOT NULL)) LIMIT 1");
        grant.Param("group_user").setAsLong()=userId;
        grant.Param("direct_user").setAsLong()=userId;
        grant.Param("url").setAsString()=fileUrl.c_str();
        grant.Execute();
        const bool allowed=grant.FetchNext();
        backPool(con);
        return allowed;
    }
    catch(SAException &e)
    {
        if(lf) lf->writeLog("密文文件授权检查失败: "+string(e.ErrText().GetMultiByteChars()));
        disconnectDB(con);
        return false;
    }
}

static bool sendToUser(long userId,const string &message)
{
    bool delivered=false;
    for(long index:g_state.onlineIndices(userId))
    {
        auto session=g_state.sessionSnapshot(index);
        if(session && wsserver && wsserver->sendMessage(session->fd,message)) delivered=true;
    }
    return delivered;
}

static void revokeAndCloseUserSessions(long userId,const string &reason)
{
    clearReauthChallengesForUser(userId);
    const auto liveIndices=g_state.onlineIndices(userId);
    const string event=JsonHelper::createJson(
        "type","session_revoked",
        "reason",reason.empty()?string("security_change"):reason);
    if(wsserver)
    {
        for(long index:liveIndices)
        {
            auto session=g_state.sessionSnapshot(index);
            if(session) wsserver->sendMessage(session->fd,event);
        }
    }
    g_state.revokeUserSessions(userId);
    if(wsserver)
    {
        for(long index:liveIndices) wsserver->close(index);
    }
}

static string trimCopy(const string &s)
{
    size_t l=0,r=s.size();
    while(l<r && (s[l]==' '||s[l]=='\t'||s[l]=='\r'||s[l]=='\n')) l++;
    while(r>l && (s[r-1]==' '||s[r-1]=='\t'||s[r-1]=='\r'||s[r-1]=='\n')) r--;
    return s.substr(l,r-l);
}

static bool isValidNewUsername(const string &value)
{
    const string username=trimCopy(value);
    if(username.size()<3 || username.size()>32) return false;
    const unsigned char first=static_cast<unsigned char>(username.front());
    if(!std::isalnum(first)) return false;
    for(unsigned char c:username)
    {
        if(!(std::isalnum(c) || c=='_' || c=='-' || c=='.')) return false;
    }
    return true;
}

static vector<string> splitCSV(const string &s)
{
    vector<string> out;
    string cur;
    for(char c:s)
    {
        if(c==',')
        {
            string t=trimCopy(cur);
            if(!t.empty()) out.push_back(t);
            cur.clear();
        }
        else
            cur.push_back(c);
    }
    string t=trimCopy(cur);
    if(!t.empty()) out.push_back(t);
    return out;
}


SAConnection* getConn();
void backPool(SAConnection *connection);
void disconnectDB(SAConnection *con);

static string sanitizeDeviceId(const string &value)
{
    string out;
    out.reserve(min<size_t>(value.size(),64));
    for(unsigned char c:value)
    {
        if(std::isalnum(c) || c=='-' || c=='_' || c=='.') out.push_back(static_cast<char>(c));
        if(out.size()>=64) break;
    }
    return out;
}

static string sanitizeLabel(const string &value,size_t maxBytes)
{
    string out;
    out.reserve(min(value.size(),maxBytes));
    for(unsigned char c:value)
    {
        if(c<0x20 || c==0x7f) continue;
        out.push_back(static_cast<char>(c));
        if(out.size()>=maxBytes) break;
    }
    return trimCopy(out);
}

static string extractHeaderValue(const string &headers,const string &name)
{
    string value;
    HttpStringUtil::get_value_header(headers,value,name);
    return sanitizeLabel(value,255);
}

static string securityHeaders(const string &contentType="application/json; charset=utf-8")
{
    return HttpStringUtil::createHeader(
        "Content-Type",contentType.c_str(),
        "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
        "Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS",
        "Access-Control-Allow-Headers","authorization, content-type, x-filename, x-upload-id, x-chunk-index, x-chunk-sha256",
        "Access-Control-Max-Age","86400",
        "Cache-Control","no-store",
        "Pragma","no-cache",
        "X-Content-Type-Options","nosniff",
        "X-Frame-Options","DENY",
        "Referrer-Policy","no-referrer",
        "Permissions-Policy","camera=(), microphone=(), geolocation=(), payment=(), usb=()",
        "Cross-Origin-Resource-Policy","same-site",
        "Strict-Transport-Security","max-age=31536000; includeSubDomains",
        "X-Permitted-Cross-Domain-Policies","none",
        "Content-Security-Policy","default-src 'none'; frame-ancestors 'none'; base-uri 'none'");
}

static string publicImageHeaders(const string &contentType)
{
    return HttpStringUtil::createHeader(
        "Content-Type",contentType.c_str(),
        "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
        "Access-Control-Allow-Methods","GET, OPTIONS",
        "Access-Control-Allow-Headers","content-type",
        "Access-Control-Max-Age","86400",
        "Cache-Control","public, max-age=3600, immutable",
        "X-Content-Type-Options","nosniff",
        "X-Frame-Options","DENY",
        "Referrer-Policy","no-referrer",
        "Cross-Origin-Resource-Policy","same-site",
        "Strict-Transport-Security","max-age=31536000; includeSubDomains",
        "Content-Security-Policy","default-src 'none'; frame-ancestors 'none'; base-uri 'none'");
}

static void auditSecurityEvent(long userId,const string &eventType,
                               const string &deviceId,const string &detailJson="{}")
{
    SAConnection *con=getConn();
    if(!con) return;
    try
    {
        SACommand cmd(con,
            "INSERT INTO t_security_event(user_id,event_type,device_id,detail_json,created_at) "
            "VALUES(:u,:e,:d,:j,:t)");
        cmd.Param("u").setAsLong()=userId>0?userId:0;
        cmd.Param("e").setAsString()=sanitizeLabel(eventType,64).c_str();
        cmd.Param("d").setAsString()=sanitizeDeviceId(deviceId).c_str();
        cmd.Param("j").setAsString()=detailJson.c_str();
        cmd.Param("t").setAsLong()=static_cast<long>(sttveil::unixTimeMilliseconds());
        cmd.Execute();
        backPool(con);
    }
    catch(SAException &e)
    {
        if(lf) lf->writeLog("安全审计写入失败: "+string(e.ErrText().GetMultiByteChars()));
        disconnectDB(con);
    }
}

static bool upsertDeviceRecord(const userInf &session)
{
    if(session.id<=0 || session.device_id.empty()) return false;
    SAConnection *con=getConn();
    if(!con) return false;
    try
    {
        const long now=static_cast<long>(sttveil::unixTimeMilliseconds());
        SACommand cmd(con,
            "INSERT INTO t_device(user_id,device_id,device_name,user_agent,first_seen_at,last_seen_at,revoked_at) "
            "VALUES(:u,:d,:n,:a,:t,:t,NULL) "
            "ON DUPLICATE KEY UPDATE device_name=VALUES(device_name),user_agent=VALUES(user_agent),"
            "last_seen_at=VALUES(last_seen_at),revoked_at=NULL");
        cmd.Param("u").setAsLong()=session.id;
        cmd.Param("d").setAsString()=session.device_id.c_str();
        cmd.Param("n").setAsString()=session.device_name.c_str();
        cmd.Param("a").setAsString()=session.user_agent.c_str();
        cmd.Param("t").setAsLong()=now;
        cmd.Execute();
        backPool(con);
        return true;
    }
    catch(SAException &e)
    {
        if(lf) lf->writeLog("设备登记失败: "+string(e.ErrText().GetMultiByteChars()));
        disconnectDB(con);
        return false;
    }
}


static vector<string> enforceDeviceLimit(long userId,const string &currentDeviceId)
{
    vector<string> revoked;
    if(userId<=0 || g_authCfg.max_devices_per_user<=0) return revoked;
    SAConnection *con=getConn();
    if(!con) return revoked;
    try
    {
        SACommand count(con,
            "SELECT device_id FROM t_device WHERE user_id=:u AND revoked_at IS NULL "
            "ORDER BY last_seen_at DESC, id DESC");
        count.Param("u").setAsLong()=userId;
        count.Execute();
        vector<string> active;
        while(count.FetchNext())
            active.push_back(count.Field("device_id").asString().GetMultiByteChars());
        for(size_t i=static_cast<size_t>(g_authCfg.max_devices_per_user);i<active.size();++i)
        {
            if(active[i]==currentDeviceId) continue;
            SACommand upd(con,
                "UPDATE t_device SET revoked_at=:t WHERE user_id=:u AND device_id=:d AND revoked_at IS NULL");
            upd.Param("t").setAsLong()=static_cast<long>(sttveil::unixTimeMilliseconds());
            upd.Param("u").setAsLong()=userId;
            upd.Param("d").setAsString()=active[i].c_str();
            upd.Execute();
            revoked.push_back(active[i]);
        }
        backPool(con);
    }
    catch(SAException &e)
    {
        if(lf) lf->writeLog("设备上限检查失败: "+string(e.ErrText().GetMultiByteChars()));
        disconnectDB(con);
    }
    for(const auto &deviceId:revoked)
        revokeAndCloseDeviceSessions(userId,deviceId,"device_limit");
    return revoked;
}

static void markDeviceRevoked(long userId,const string &deviceId)
{
    if(userId<=0 || deviceId.empty()) return;
    SAConnection *con=getConn();
    if(!con) return;
    try
    {
        SACommand cmd(con,
            "UPDATE t_device SET revoked_at=:t WHERE user_id=:u AND device_id=:d");
        cmd.Param("t").setAsLong()=static_cast<long>(sttveil::unixTimeMilliseconds());
        cmd.Param("u").setAsLong()=userId;
        cmd.Param("d").setAsString()=deviceId.c_str();
        cmd.Execute();
        backPool(con);
    }
    catch(SAException &e)
    {
        if(lf) lf->writeLog("设备撤销记录失败: "+string(e.ErrText().GetMultiByteChars()));
        disconnectDB(con);
    }
}

static vector<long> revokeAndCloseDeviceSessions(long userId,const string &deviceId,
                                                  const string &reason)
{
    vector<long> live;
    for(const auto &session:g_state.sessionSnapshotsForUser(userId))
        if(session.device_id==deviceId && session.fd>=0) live.push_back(session.fd);
    const string event=JsonHelper::createJson("type","session_revoked","reason",reason,
                                               "device_id",deviceId);
    if(wsserver)
        for(long fd:live) wsserver->sendMessage(fd,event);
    g_state.revokeDeviceSessions(userId,deviceId);
    markDeviceRevoked(userId,deviceId);
    auditSecurityEvent(userId,"device_revoked",deviceId,
        JsonHelper::createJson("reason",reason));
    if(wsserver)
        for(long fd:live) wsserver->close(fd);
    return live;
}

static bool loadRuntimeConfig()
{
    const auto result=sttveil::loadRuntimeConfig("./config/database.conf","./config/service.conf");
    g_dbCfg=result.config.db;
    g_authCfg=result.config.auth;
    g_httpCfg=result.config.http;
    g_wsCfg=result.config.ws;
    if(!result.databaseFileLoaded && lf)
        lf->writeLog("配置提示: 未读取到 ./config/database.conf，使用默认值");
    if(!result.serviceFileLoaded && lf)
        lf->writeLog("配置提示: 未读取到 ./config/service.conf，使用默认值");
    if(!result.error.empty())
    {
        if(lf) lf->writeLog("配置错误: "+result.error);
        return false;
    }
    if(lf) lf->writeLog("配置加载完成: db="+g_dbCfg.host+":"+to_string(g_dbCfg.port)+"/"+g_dbCfg.database
        +", http_port="+to_string(g_httpCfg.listen_port)
        +", ws_port="+to_string(g_wsCfg.listen_port)
        +", max_upload_bytes="+to_string(g_httpCfg.max_upload_bytes));
    return true;
}

// Extract raw JSON object assigned to a key from a larger JSON text.
// Example: key=payload in {"payload":{"kind":"text","text":"..."}}
static bool extractJsonObjectField(const string &json,const string &key,string &out)
{
    string tag="\"" + key + "\"";
    size_t kp=json.find(tag);
    if(kp==string::npos) return false;
    size_t p=json.find(':',kp+tag.size());
    if(p==string::npos) return false;
    ++p;
    while(p<json.size() && (json[p]==' '||json[p]=='\t'||json[p]=='\r'||json[p]=='\n')) ++p;
    if(p>=json.size() || json[p]!='{') return false;
    size_t start=p;
    int depth=0;
    bool inStr=false,esc=false;
    for(size_t i=p;i<json.size();++i)
    {
        char ch=json[i];
        if(inStr)
        {
            if(esc) esc=false;
            else if(ch=='\\') esc=true;
            else if(ch=='"') inStr=false;
            continue;
        }
        if(ch=='"') { inStr=true; continue; }
        if(ch=='{') depth++;
        else if(ch=='}')
        {
            depth--;
            if(depth==0)
            {
                out=json.substr(start,i-start+1);
                return true;
            }
        }
    }
    return false;
}

void addGroupMemberMem(const long &group_id,const long &user_id);

bool isGroupMember(const long &group_id,const long &user_id)
{
    {
        lock_guard<recursive_mutex> lock(g_state.mutex);
        auto gi=groupMembers.find(group_id);
        if(gi!=groupMembers.end() && gi->second.find(user_id)!=gi->second.end())
            return true;
    }

    // fallback: 服务重启后内存缓存未命中时，直接查库并回填缓存
    SAConnection *con=getConn();
    if(con==nullptr) return false;
    try
    {
        SACommand cmd(con,
        "SELECT 1 FROM t_group_member WHERE group_id=:g AND user_id=:u LIMIT 1");
        cmd.Param("g").setAsLong()=group_id;
        cmd.Param("u").setAsLong()=user_id;
        cmd.Execute();
        bool ok=cmd.FetchNext();
        backPool(con);
        if(ok) addGroupMemberMem(group_id,user_id);
        return ok;
    }
    catch(...)
    {
        disconnectDB(con);
        return false;
    }
}

void addGroupMemberMem(const long &group_id,const long &user_id)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    groupMembers[group_id].insert(user_id);
    userGroups[user_id].insert(group_id);
}

long getGroupEpoch(const long &group_id)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto gi=idToGroup.find(group_id);
    if(gi==idToGroup.end()) return 1;
    return gi->second.key_epoch<=0 ? 1 : gi->second.key_epoch;
}

void notifyGroupEpochChanged(const long &group_id,const unordered_set<long> &extraNotify={})
{
    long epoch=1;
    unordered_set<long> targets=extraNotify;
    {
        lock_guard<recursive_mutex> lock(g_state.mutex);
        auto gi=idToGroup.find(group_id);
        if(gi==idToGroup.end()) return;
        epoch=gi->second.key_epoch<=0?1:gi->second.key_epoch;
        auto mi=groupMembers.find(group_id);
        if(mi!=groupMembers.end()) targets.insert(mi->second.begin(),mi->second.end());
    }
    const string msg=JsonHelper::createJson("type","group_key_epoch","group_id",group_id,"key_epoch",epoch);
    for(auto uid:targets)
    {
        sendToUser(uid,msg);
        sendToUser(uid,"{ \"type\": \"groups_refresh\" }");
    }
}

struct GroupMemberMutationResult
{
    bool ok=false;
    bool changed=false;
    bool groupFound=false;
    long epoch=1;
    string error;
};

static optional<GroupInfo> groupInfoSnapshot(long groupId)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto it=idToGroup.find(groupId);
    if(it==idToGroup.end()) return nullopt;
    return it->second;
}

static vector<long> groupMemberIdsSnapshot(long groupId)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    vector<long> out;
    auto it=groupMembers.find(groupId);
    if(it!=groupMembers.end()) out.assign(it->second.begin(),it->second.end());
    return out;
}

static void removeGroupMemberMem(long groupId,long userId)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    auto members=groupMembers.find(groupId);
    if(members!=groupMembers.end())
    {
        members->second.erase(userId);
        if(members->second.empty()) groupMembers.erase(members);
    }
    auto memberships=userGroups.find(userId);
    if(memberships!=userGroups.end())
    {
        memberships->second.erase(groupId);
        if(memberships->second.empty()) userGroups.erase(memberships);
    }
}

static vector<long> removeGroupMem(long groupId)
{
    lock_guard<recursive_mutex> lock(g_state.mutex);
    vector<long> members;
    auto memberIt=groupMembers.find(groupId);
    if(memberIt!=groupMembers.end())
    {
        members.assign(memberIt->second.begin(),memberIt->second.end());
        for(long userId:memberIt->second)
        {
            auto userIt=userGroups.find(userId);
            if(userIt!=userGroups.end())
            {
                userIt->second.erase(groupId);
                if(userIt->second.empty()) userGroups.erase(userIt);
            }
        }
        groupMembers.erase(memberIt);
    }
    idToGroup.erase(groupId);
    return members;
}

// 成员关系和 key_epoch 必须在同一个数据库事务内修改。
// 事务先锁 t_group 行，再锁成员行；group_send 使用同样的锁顺序，避免
// “踢人/退群已经提交，但旧请求仍写入群消息”的竞态。
static GroupMemberMutationResult mutateGroupMemberAndEpoch(long groupId,long userId,bool addMember)
{
    GroupMemberMutationResult result;
    SAConnection *con=getConn();
    if(con==nullptr)
    {
        result.error="服务器错误";
        return result;
    }
    bool transactionOpen=false;
    try
    {
        SACommand begin(con,"START TRANSACTION");
        begin.Execute();
        transactionOpen=true;

        if(addMember)
        {
            // 与账号注销串行化，避免“注销事务刚读取完群列表，又被邀请入群”
            // 导致成员被删除却没有推进该群 key_epoch。
            SACommand userLock(con,"SELECT id FROM t_user WHERE id=:u FOR UPDATE");
            userLock.Param("u").setAsLong()=userId;
            userLock.Execute();
            if(!userLock.FetchNext())
            {
                SACommand rollback(con,"ROLLBACK");
                rollback.Execute();
                transactionOpen=false;
                backPool(con);
                result.error="用户不存在";
                return result;
            }
        }

        SACommand groupLock(con,"SELECT key_epoch FROM t_group WHERE id=:g FOR UPDATE");
        groupLock.Param("g").setAsLong()=groupId;
        groupLock.Execute();
        if(!groupLock.FetchNext())
        {
            SACommand rollback(con,"ROLLBACK");
            rollback.Execute();
            transactionOpen=false;
            backPool(con);
            result.error="群不存在";
            return result;
        }
        result.groupFound=true;
        result.epoch=max<long>(1,groupLock.Field("key_epoch").asLong());

        SACommand memberLock(con,
            "SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE");
        memberLock.Param("g").setAsLong()=groupId;
        memberLock.Param("u").setAsLong()=userId;
        memberLock.Execute();
        const bool exists=memberLock.FetchNext();
        const string role=exists?memberLock.Field("role").asString().GetMultiByteChars():string();

        if(addMember && exists)
        {
            SACommand commit(con,"COMMIT");
            commit.Execute();
            transactionOpen=false;
            backPool(con);
            result.ok=true;
            result.changed=false;
            return result;
        }
        if(!addMember && !exists)
        {
            SACommand commit(con,"COMMIT");
            commit.Execute();
            transactionOpen=false;
            backPool(con);
            result.ok=true;
            result.changed=false;
            return result;
        }
        if(!addMember && role=="owner")
        {
            SACommand rollback(con,"ROLLBACK");
            rollback.Execute();
            transactionOpen=false;
            backPool(con);
            result.error="不能移除群主";
            return result;
        }

        if(addMember)
        {
            SACommand insert(con,
                "INSERT INTO t_group_member(group_id,user_id,role) VALUES(:g,:u,'member')");
            insert.Param("g").setAsLong()=groupId;
            insert.Param("u").setAsLong()=userId;
            insert.Execute();
            if(insert.RowsAffected()!=1) throw SAException(0,"group member insert affected unexpected rows");
        }
        else
        {
            SACommand remove(con,
                "DELETE FROM t_group_member WHERE group_id=:g AND user_id=:u AND role<>'owner'");
            remove.Param("g").setAsLong()=groupId;
            remove.Param("u").setAsLong()=userId;
            remove.Execute();
            if(remove.RowsAffected()!=1) throw SAException(0,"group member delete affected unexpected rows");
        }

        SACommand bump(con,"UPDATE t_group SET key_epoch=key_epoch+1 WHERE id=:g");
        bump.Param("g").setAsLong()=groupId;
        bump.Execute();
        if(bump.RowsAffected()!=1) throw SAException(0,"group epoch update affected unexpected rows");

        SACommand epoch(con,"SELECT key_epoch FROM t_group WHERE id=:g");
        epoch.Param("g").setAsLong()=groupId;
        epoch.Execute();
        if(!epoch.FetchNext()) throw SAException(0,"group epoch read failed");
        result.epoch=max<long>(1,epoch.Field("key_epoch").asLong());

        SACommand commit(con,"COMMIT");
        commit.Execute();
        transactionOpen=false;
        backPool(con);

        {
            lock_guard<recursive_mutex> lock(g_state.mutex);
            auto group=idToGroup.find(groupId);
            if(group!=idToGroup.end()) group->second.key_epoch=result.epoch;
        }
        if(addMember) addGroupMemberMem(groupId,userId);
        else removeGroupMemberMem(groupId,userId);

        result.ok=true;
        result.changed=true;
        return result;
    }
    catch(SAException &e)
    {
        if(transactionOpen)
        {
            try { SACommand rollback(con,"ROLLBACK"); rollback.Execute(); } catch(...) {}
        }
        result.error=e.ErrText().GetMultiByteChars();
        disconnectDB(con);
        return result;
    }
    catch(...)
    {
        if(transactionOpen)
        {
            try { SACommand rollback(con,"ROLLBACK"); rollback.Execute(); } catch(...) {}
        }
        result.error="服务器错误";
        disconnectDB(con);
        return result;
    }
}

struct AuthorizedGroupRemovalResult
{
    bool ok=false;
    bool changed=false;
    long epoch=0;
    string error;
};

// 群主可移除任意非群主成员；管理员只能移除普通成员。
// 权限检查、成员删除和 key_epoch 推进位于同一事务。
static AuthorizedGroupRemovalResult removeGroupMemberAuthorized(long groupId,long actorId,long targetId)
{
    AuthorizedGroupRemovalResult result;
    SAConnection *con=getConn();
    if(!con){ result.error="服务器错误"; return result; }
    bool tx=false;
    try
    {
        SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
        SACommand group(con,"SELECT key_epoch FROM t_group WHERE id=:g FOR UPDATE");
        group.Param("g").setAsLong()=groupId; group.Execute();
        if(!group.FetchNext()) throw SAException(0,"group_not_found");
        result.epoch=max<long>(1,group.Field("key_epoch").asLong());

        SACommand actor(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE");
        actor.Param("g").setAsLong()=groupId; actor.Param("u").setAsLong()=actorId; actor.Execute();
        if(!actor.FetchNext()) throw SAException(0,"permission_denied");
        const string actorRole=actor.Field("role").asString().GetMultiByteChars();
        if(actorRole!="owner" && actorRole!="admin") throw SAException(0,"permission_denied");

        SACommand target(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE");
        target.Param("g").setAsLong()=groupId; target.Param("u").setAsLong()=targetId; target.Execute();
        if(!target.FetchNext())
        {
            SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con);
            result.ok=true; return result;
        }
        const string targetRole=target.Field("role").asString().GetMultiByteChars();
        if(targetRole=="owner") throw SAException(0,"cannot_remove_owner");
        if(actorRole=="admin" && targetRole!="member") throw SAException(0,"admin_cannot_remove_admin");

        SACommand remove(con,"DELETE FROM t_group_member WHERE group_id=:g AND user_id=:u AND role<>'owner'");
        remove.Param("g").setAsLong()=groupId; remove.Param("u").setAsLong()=targetId; remove.Execute();
        if(remove.RowsAffected()!=1) throw SAException(0,"member_delete_failed");
        SACommand bump(con,"UPDATE t_group SET key_epoch=key_epoch+1 WHERE id=:g");
        bump.Param("g").setAsLong()=groupId; bump.Execute();
        if(bump.RowsAffected()!=1) throw SAException(0,"epoch_update_failed");
        SACommand epoch(con,"SELECT key_epoch FROM t_group WHERE id=:g");
        epoch.Param("g").setAsLong()=groupId; epoch.Execute();
        if(!epoch.FetchNext()) throw SAException(0,"epoch_read_failed");
        result.epoch=max<long>(1,epoch.Field("key_epoch").asLong());
        SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con);

        {
            lock_guard<recursive_mutex> lock(g_state.mutex);
            auto groupIt=idToGroup.find(groupId);
            if(groupIt!=idToGroup.end()) groupIt->second.key_epoch=result.epoch;
        }
        removeGroupMemberMem(groupId,targetId);
        result.ok=true; result.changed=true; return result;
    }
    catch(SAException &e)
    {
        if(tx){ try{SACommand rollback(con,"ROLLBACK");rollback.Execute();}catch(...){} }
        const string raw=e.ErrText().GetMultiByteChars();
        if(raw.find("group_not_found")!=string::npos) result.error="群不存在";
        else if(raw.find("permission_denied")!=string::npos) result.error="需要群主或管理员权限";
        else if(raw.find("cannot_remove_owner")!=string::npos) result.error="不能移除群主";
        else if(raw.find("admin_cannot_remove_admin")!=string::npos) result.error="管理员不能移除其他管理员";
        else result.error="移除失败";
        disconnectDB(con); return result;
    }
}

static void notifyGroupMemberRemoved(long groupId,long userId,const string &reason,long epoch)
{
    sendToUser(userId,JsonHelper::createJson(
        "type","group_membership_removed","group_id",groupId,
        "reason",reason,"key_epoch",epoch));
    sendToUser(userId,"{ \"type\": \"groups_refresh\" }");
    notifyGroupEpochChanged(groupId);
}

static void notifyGroupMemberAdded(long groupId,long userId,long epoch)
{
    sendToUser(userId,JsonHelper::createJson(
        "type","group_membership_added","group_id",groupId,"key_epoch",epoch));
    notifyGroupEpochChanged(groupId);
}

static void notifyGroupDeleted(long groupId,const vector<long> &memberIds,const string &reason)
{
    const string event=JsonHelper::createJson(
        "type","group_deleted","group_id",groupId,"reason",reason);
    for(long userId:memberIds)
    {
        sendToUser(userId,event);
        sendToUser(userId,"{ \"type\": \"groups_refresh\" }");
    }
}

// 返回值：
// -2 超过配置的头像大小上限
// -1 非 PNG / JPEG / WEBP
//  0 PNG
//  1 JPEG
//  2 WEBP
int detectImage(const string &data,const size_t maxSize)
{
    // 1) 大小限制
    if (data.size() > maxSize)
        return -2;

    // 至少要能放下最短的 magic
    if (data.size() < 12)
        return -1;

    const uint8_t *b = reinterpret_cast<const uint8_t*>(data.data());

    // 2) PNG: 89 50 4E 47 0D 0A 1A 0A
    if (data.size() >= 8 &&
        b[0] == 0x89 && b[1] == 0x50 && b[2] == 0x4E && b[3] == 0x47 &&
        b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A)
    {
        return 0;
    }

    // 3) JPEG: FF D8 FF
    if (data.size() >= 3 &&
        b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
    {
        return 1;
    }

    // 4) WEBP: RIFF xxxx WEBP
    // 52 49 46 46 ???? 57 45 42 50
    if (data.size() >= 12 &&
        b[0] == 0x52 && b[1] == 0x49 && b[2] == 0x46 && b[3] == 0x46 &&
        b[8] == 0x57 && b[9] == 0x45 && b[10] == 0x42 && b[11] == 0x50)
    {
        return 2;
    }

    return -1;
}
std::string hexDecode(const std::string& hex)
{
    auto hexVal = [](char c)->int {
        if(c>='0' && c<='9') return c-'0';
        if(c>='a' && c<='f') return c-'a'+10;
        if(c>='A' && c<='F') return c-'A'+10;
        return -1;
    };

    if(hex.empty() || (hex.length() % 2) != 0) return "";

    std::string output;
    output.reserve(hex.length() / 2);
    for(size_t i=0;i<hex.length();i+=2)
    {
        int hi=hexVal(hex[i]);
        int lo=hexVal(hex[i+1]);
        if(hi<0 || lo<0) return "";
        output.push_back(static_cast<char>((hi<<4)|lo));
    }
    return output;
}


static bool looksLikeHexText(const std::string &s)
{
    if(s.empty() || (s.size()%2)!=0) return false;
    for(char c:s)
    {
        bool ok=(c>='0'&&c<='9')||(c>='a'&&c<='f')||(c>='A'&&c<='F');
        if(!ok) return false;
    }
    return true;
}

static bool looksLikeJsonContainer(const std::string &s)
{
    string t=trimCopy(s);
    if(t.size()<2) return false;
    if(t.front()=='{' && t.back()=='}') return true;
    if(t.front()=='[' && t.back()==']') return true;
    return false;
}

static std::string decodePayloadJsonStored(const std::string &stored)
{
    string t=trimCopy(stored);
    if(t.empty()) return "";
    if(looksLikeJsonContainer(t)) return t;
    if(looksLikeHexText(t))
    {
        string d=hexDecode(t);
        d=trimCopy(d);
        if(looksLikeJsonContainer(d)) return d;
    }
    return "";
}

bool connectDB(SAConnection *con)
{
        try
        {
            string dbConn=g_dbCfg.host+","+to_string(g_dbCfg.port)+"@"+g_dbCfg.database;
            con->Connect(
            dbConn, 
            g_dbCfg.user,
            g_dbCfg.password,
            SA_MySQL_Client
        );
		if(con->isConnected())
        {
            connNum++;
            lf->writeLog("创建数据库新连接成功 目前连接数量= "+to_string(connNum));
            //con->setAutoCommit(SA_AutoCommitOff);
            SACommand cmd(con, "SET NAMES "+g_dbCfg.charset);
            cmd.Execute();
            con->setOption("ClientCharset="+g_dbCfg.charset);
            return true;
        }
        else
        {
            lf->writeLog("创建数据库新连接失败");
            con->Disconnect();
            return false;
        }
        }
        catch(SAException &ex)
        {
            if(con && con->isConnected())
            {
                con->Disconnect();
                connNum.fetch_sub(1);
            }
            lf->writeLog(string("连接数据库失败 error: ")+ex.ErrText().GetMultiByteChars());
            return false;
        }
}

static MYSQL* connectDBNative(string &err)
{
    MYSQL *conn=mysql_init(nullptr);
    if(!conn)
    {
        err="mysql_init failed";
        return nullptr;
    }
    mysql_options(conn, MYSQL_SET_CHARSET_NAME, g_dbCfg.charset.c_str());
    if(!mysql_real_connect(conn,g_dbCfg.host.c_str(),g_dbCfg.user.c_str(),g_dbCfg.password.c_str(),g_dbCfg.database.c_str(),(unsigned int)g_dbCfg.port,nullptr,0))
    {
        err=mysql_error(conn);
        mysql_close(conn);
        return nullptr;
    }
    if(mysql_set_character_set(conn,g_dbCfg.charset.c_str())!=0)
    {
        err=mysql_error(conn);
        mysql_close(conn);
        return nullptr;
    }
    if(mysql_query(conn,("SET NAMES "+g_dbCfg.charset).c_str())!=0)
    {
        err=mysql_error(conn);
        mysql_close(conn);
        return nullptr;
    }
    return conn;
}
static bool collectSchemaValues(MYSQL *connection,const string &sql,unordered_set<string> &values)
{
    if(mysql_query(connection,sql.c_str())!=0)
    {
        lf->writeLog("数据库结构验证查询失败: "+string(mysql_error(connection)));
        return false;
    }
    MYSQL_RES *result=mysql_store_result(connection);
    if(!result)
    {
        lf->writeLog("数据库结构验证读取失败: "+string(mysql_error(connection)));
        return false;
    }
    MYSQL_ROW row;
    while((row=mysql_fetch_row(result))!=nullptr)
        if(row[0]) values.emplace(row[0]);
    mysql_free_result(result);
    return true;
}

static bool verifyRequiredSchema()
{
    string error;
    MYSQL *connection=connectDBNative(error);
    if(!connection)
    {
        lf->writeLog("数据库结构验证连接失败: "+error);
        return false;
    }

    unordered_set<string> tables,columns,indexes;
    const bool queried=
        collectSchemaValues(connection,
            "SELECT TABLE_NAME FROM information_schema.TABLES WHERE TABLE_SCHEMA=DATABASE()",tables) &&
        collectSchemaValues(connection,
            "SELECT CONCAT(TABLE_NAME,'.',COLUMN_NAME) FROM information_schema.COLUMNS "
            "WHERE TABLE_SCHEMA=DATABASE()",columns) &&
        collectSchemaValues(connection,
            "SELECT CONCAT(TABLE_NAME,'.',INDEX_NAME) FROM information_schema.STATISTICS "
            "WHERE TABLE_SCHEMA=DATABASE()",indexes);
    mysql_close(connection);
    if(!queried) return false;

    const vector<string> requiredTables={
        "t_user","t_friend","t_message","t_group","t_group_member","t_group_message",
        "t_read_receipt","t_file_upload","t_file_upload_chunk","t_device",
        "t_security_event","t_group_invitation","t_file_grant"
    };
    const vector<string> requiredColumns={
        "t_user.display_name","t_friend.blocked_by",
        "t_message.message_uid","t_message.client_msg_id","t_message.server_ts",
        "t_group_message.message_uid","t_group_message.client_msg_id","t_group_message.server_ts",
        "t_group.key_epoch","t_group.announcement",
        "t_group_member.role","t_group_member.muted_until"
    };
    const vector<string> requiredIndexes={
        "t_message.uk_t_message_sender_client",
        "t_group_message.uk_t_group_message_sender_client",
        "t_group_member.uk_t_group_member_group_user",
        "t_device.uk_t_device_user_device",
        "t_file_grant.uk_t_file_grant_scope"
    };
    vector<string> missing;
    for(const auto &name:requiredTables) if(!tables.count(name)) missing.push_back("table:"+name);
    for(const auto &name:requiredColumns) if(!columns.count(name)) missing.push_back("column:"+name);
    for(const auto &name:requiredIndexes) if(!indexes.count(name)) missing.push_back("index:"+name);
    if(!missing.empty())
    {
        string detail;
        for(const auto &name:missing){ if(!detail.empty()) detail+=", "; detail+=name; }
        lf->writeLog("数据库结构不完整，请先执行 migrations/002_upgrade_to_v0.9.0.sql。缺失: "+detail);
        return false;
    }
    return true;
}

void disconnectDB(SAConnection *con)
{
    if(!con) return;
    const bool wasConnected=con->isConnected();
    con->Disconnect();
    if(wasConnected)
    {
        const int remaining=max(0,connNum.fetch_sub(1)-1);
        if(lf) lf->writeLog("数据库断开连接 目前连接数量= "+to_string(remaining));
    }
    delete con;
    conn_pool_cv.notify_one();
}
SAConnection* getConn()
{
    const auto deadline=chrono::steady_clock::now()+chrono::milliseconds(g_dbCfg.pool_acquire_timeout_ms);
    while(true)
    {
        unique_lock<mutex> lock(conn_pool_mutex);
        while(!conn_pool.empty())
        {
            SAConnection *connection=conn_pool.front();
            conn_pool.pop();
            if(connection && connection->isConnected()) return connection;
            lock.unlock();
            disconnectDB(connection);
            lock.lock();
        }

        if(connNum.load()+connCreating<g_dbCfg.pool_max_connections)
        {
            ++connCreating;
            lock.unlock();
            unique_ptr<SAConnection> created=make_unique<SAConnection>();
            const bool connected=connectDB(created.get());
            lock.lock();
            --connCreating;
            conn_pool_cv.notify_one();
            lock.unlock();
            if(connected) return created.release();
            return nullptr;
        }

        if(conn_pool_cv.wait_until(lock,deadline)==cv_status::timeout)
        {
            if(lf) lf->writeLog("数据库连接池获取超时，最大连接数="+to_string(g_dbCfg.pool_max_connections));
            return nullptr;
        }
    }
}
void backPool(SAConnection *connection)
{
    if(!connection) return;
    if(!connection->isConnected())
    {
        disconnectDB(connection);
        return;
    }
    {
        lock_guard<mutex> lock(conn_pool_mutex);
        conn_pool.push(connection);
    }
    conn_pool_cv.notify_one();
}
bool loadData()//从数据库导入数据
{
    lf->writeLog("导入数据开始...");
    //导入名字->id表
    //数据库
    SAConnection *con;
                    while(1)
                    {
                        con=getConn();
                        if(con==nullptr)
                        {
                            lf->writeLog("导入数据失败，没能获取到数据库连接池的连接");
                            sleep(1);
                        }
                        else
                        {
                            break;
                        }
                    }
                    try
                    {
                        //获取username和id
                        SACommand cmd(con,
                        "SELECT username,id,avatar_url,pubkey_alg,pubkey_curve,pubkey_spki,display_name FROM t_user");
                        cmd.Execute();

                    while (cmd.FetchNext())
                    {
                        long id = cmd.Field(2).asLong();
                        string username=cmd.Field(1).asString().GetMultiByteChars();
                        string avatar_url=cmd.Field(3).asString().GetMultiByteChars();
                        string pubkey_alg=cmd.Field(4).asString().GetMultiByteChars();
                        string pubkey_curve=cmd.Field(5).asString().GetMultiByteChars();
                        string pubkey_spki=cmd.Field(6).asString().GetMultiByteChars();
                        string display_name=cmd.Field(7).asString().GetMultiByteChars();
                        if(display_name.empty()) display_name=username;
                        if(!isValidNewUsername(username) || pubkey_alg!="ECDH" || pubkey_curve!="P-256" ||
                           !sttveil::isValidP256SpkiBase64(pubkey_spki))
                            throw SAException(0,("invalid user identity record: "+username).c_str());
                        usernameToInf.emplace(username,Inf{id,username,avatar_url,pubkey_alg,pubkey_curve,pubkey_spki,display_name});
                        idToInf.emplace(id,Inf{id,username,avatar_url,pubkey_alg,pubkey_curve,pubkey_spki,display_name});
                    }

                    

                

                    
                    //获取好友关系
                    SACommand cmdd(con,
                    "SELECT user_id,peer_id FROM t_friend WHERE status=:c");
                    
                    cmdd.Param("c").setAsString() = "accepted";
                    
                    cmdd.Execute();

                    while(cmdd.FetchNext())
                    {
                        long id1 = cmdd.Field(1).asLong();
                        long id2 = cmdd.Field(2).asLong();
                        //为id1
                        auto ii=idToRelationship.find(id1);
                        if(ii==idToRelationship.end())
                        {
                            idToRelationship.emplace(id1,unordered_map<long,int>{{id2,1}});
                        }
                        else
                        {
                            ii->second.emplace(id2,1);
                        }
                        //为id2
                        auto jj=idToRelationship.find(id2);
                        if(jj==idToRelationship.end())
                        {
                            idToRelationship.emplace(id2,unordered_map<long,int>{{id1,1}});
                        }
                        else
                        {
                            jj->second.emplace(id1,1);
                        }
                    }

                    SACommand cg(con,
                    "SELECT id,name,owner_id,key_epoch FROM t_group");
                    cg.Execute();
                    while(cg.FetchNext())
                    {
                        long gid=cg.Field("id").asLong();
                        string gname=cg.Field("name").asString().GetMultiByteChars();
                        long owner=cg.Field("owner_id").asLong();
                        long epoch=cg.Field("key_epoch").asLong();
                        if(epoch<=0) epoch=1;
                        idToGroup.insert_or_assign(gid,GroupInfo{gid,gname,owner,epoch});
                    }

                    SACommand cgm(con,
                    "SELECT group_id,user_id FROM t_group_member");
                    cgm.Execute();
                    while(cgm.FetchNext())
                    {
                        long gid=cgm.Field("group_id").asLong();
                        long uid=cgm.Field("user_id").asLong();
                        addGroupMemberMem(gid,uid);
                    }

                    //获取最后的消息
                    SACommand cmddd(con,
                    "SELECT from_id,to_id,MAX(ts) AS max_ts FROM t_message GROUP BY from_id, to_id");
                    
                    
                    cmddd.Execute();

                    while(cmddd.FetchNext())
                    {
                        long id1 = cmddd.Field(1).asLong();
                        long id2 = cmddd.Field(2).asLong();
                        long ts=cmddd.Field(3).asLong();
                        //入表
                        auto ii=latest_test.find(id1);
                        if(ii==latest_test.end())
                        {
                            latest_test.emplace(id1,unordered_map<long,long>{{id2,ts}});
                        }
                        else
                        {
                            ii->second.emplace(id2,ts);
                        }
                        
                    }
                    backPool(con);
                    con=nullptr;
                    lf->writeLog("导入数据结束...开始执行服务程序...");
                    return true;

                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("loadData: 数据库连接异常，拒绝在部分缓存状态下启动服务。");
                            if(con) disconnectDB(con);
                            return false;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("loadData: SQL 错误 msg="+string(e.ErrText().GetMultiByteChars())+"，拒绝在部分缓存状态下启动服务。");
                        if(con) disconnectDB(con);
                        return false;
                        
                    }
    return false;
}
int main(int argc, char* argv[])
{   
    
    lf = new LogFile();
    ServerSetting::init(lf, "Chinese");
    if(!ServerSetting::blockTerminationSignals())
    {
        lf->writeLog("启动失败: 无法在工作线程创建前阻塞 SIGTERM/SIGINT");
        return 1;
    }
    if(!loadRuntimeConfig()) return 1;
    if(g_dbCfg.host.empty() || g_dbCfg.database.empty() || g_dbCfg.user.empty())
    {
        lf->writeLog("启动失败: 数据库配置不完整，请检查 host/database/user");
        return 1;
    }
    if(g_dbCfg.password.empty())
    {
        lf->writeLog("启动失败: 数据库密码为空，请在 config/database.conf 设置 db.password");
        return 1;
    }
    if(g_httpCfg.cors_allow_origin.empty())
    {
        lf->writeLog("启动失败: CORS 前端地址为空，请设置 http.cors_allow_origin");
        return 1;
    }
    if(g_httpCfg.tls_cert.empty() || g_httpCfg.tls_key.empty())
    {
        lf->writeLog("启动失败: HTTP TLS 证书或私钥为空，已拒绝启动（仅允许 HTTPS）");
        return 1;
    }
    if(g_wsCfg.tls_cert.empty() || g_wsCfg.tls_key.empty())
    {
        lf->writeLog("启动失败: WebSocket TLS 证书或私钥为空，已拒绝启动（仅允许 WSS）");
        return 1;
    }
    g_uploadStore=make_unique<sttveil::ChunkUploadStore>(
        filesystem::path("STTChat_Resources"),
        g_httpCfg.max_upload_bytes,
        2 * 1024 * 1024,
        g_httpCfg.max_active_uploads_per_user,
        g_httpCfg.max_storage_bytes_per_user,
        g_httpCfg.max_files_per_user);
    if(!verifyRequiredSchema())
    {
        lf->writeLog("启动失败: 消息可靠性数据库迁移未完成");
        return 1;
    }
    if(!loadData())
    {
        lf->writeLog("启动失败: 数据缓存导入不完整，拒绝在部分状态下提供服务");
        return 1;
    }
    httpserver = new HttpServer(
        g_httpCfg.maxFD,
        g_httpCfg.buffer_size_kb,
        g_httpCfg.finishQueue_cap,
        g_httpCfg.security_open,
        g_httpCfg.connectionNumLimit,
        g_httpCfg.connectionSecs,
        g_httpCfg.connectionTimes,
        g_httpCfg.requestSecs,
        g_httpCfg.requestTimes,
        g_httpCfg.checkFrequency,
        g_httpCfg.connectionTimeout
    );
    httpserver->setGracefulShutdownTimeout(5000);
    if(!httpserver->setTLS(
        g_httpCfg.tls_cert.c_str(),
        g_httpCfg.tls_key.c_str(),
        g_httpCfg.tls_pwd.c_str()
    ))
    {
        lf->writeLog("启动失败: HTTP TLS 配置无效");
        return 1;
    }
    /*
     * HTTP：从请求中提取 key（用于路由/上下文）
     */
    httpserver->setGetKeyFunction(
        [](HttpServerFDHandler&, HttpRequestInformation& inf) -> int {
            inf.ctx["key"] = inf.loc;  // use URL as key
            return 1;
        }
    );
    // 敏感入口采用比全局请求限流更严格的窗口，降低注册刷号和上传滥用。
    httpserver->setPathLimit("/register",5,60);
    httpserver->setPathLimit("/api/files/upload",30,60);
    httpserver->setPathLimit("/api/files/upload/init",30,60);
    httpserver->setPathLimit("/api/files/upload/chunk",240,60);
    httpserver->setPathLimit("/api/files/upload/complete",60,60);

    httpserver->setGlobalSolveFunction(
        [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
            if(inf.loc.find("/resources/avatars/")!=string::npos)
            {
                httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    // 只允许资源根目录内的头像文件，拒绝 URL 编码和普通目录穿越。
                    std::filesystem::path resolved;
                    string pathError;
                    if(!sttveil::secureResourcePath("STTChat_Resources",inf.loc,"/resources/avatars/",resolved,&pathError))
                    {
                        lf->writeLog("拒绝非法头像路径: "+pathError);
                        inf.ctx["body"]=string("");
                        inf.ctx["header"]=string("");
                        inf.ctx["code"]=string("404 not found");
                        return 1;
                    }
                    File f;
                    if(!f.openFile(resolved.string(),false))
                    {
                        inf.ctx["body"]=string("");
                        inf.ctx["header"]=string("");
                        inf.ctx["code"]=string("404 not found");
                        return 1;
                    }
                    string extension=resolved.extension().string();
                    std::transform(extension.begin(),extension.end(),extension.begin(),
                        [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
                    string contentType;
                    if(extension==".png") contentType="image/png";
                    else if(extension==".jpg" || extension==".jpeg") contentType="image/jpeg";
                    else if(extension==".webp") contentType="image/webp";
                    else
                    {
                        inf.ctx["body"]=string("");
                        inf.ctx["header"]=securityHeaders("text/plain; charset=utf-8");
                        inf.ctx["code"]=string("404 not found");
                        return 1;
                    }
                    string data;
                    f.readAll(data);
                    inf.ctx["body"]=move(data);
                    inf.ctx["header"]=publicImageHeaders(contentType);
                    inf.ctx["code"]=string("200");
                    return 1;
                },
                k,
                inf
                );
                return 0;
            }
            else if(inf.loc.find("/resources/files/")!=string::npos)
            {
                if (inf.type == "OPTIONS")
                {
                    return k.sendBack("",securityHeaders("application/octet-stream"))?1:-2;
                }
                if(inf.type!="GET") return -2;

                string authorization;
                HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
                const auto index=sessionIndexForBearer(authorization);
                const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
                if(!actor)
                {
                    return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),
                                      securityHeaders(),"401")?1:-2;
                }
                inf.ctx["auth_session"]=*actor;
                httpserver->putTask(
                [](HttpServerFDHandler&, HttpRequestInformation& inf) -> int {
                    const userInf actor=requestUser(inf);
                    // 除路径约束外，还要求当前账号拥有文件或属于引用该密文的会话。
                    std::filesystem::path resolved;
                    string pathError;
                    if(!sttveil::secureResourcePath("STTChat_Resources",inf.loc,"/resources/files/",resolved,&pathError))
                    {
                        if(lf) lf->writeLog("拒绝非法文件路径: "+pathError);
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","not_found");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("404");
                        return 1;
                    }
                    if(!canAccessEncryptedFile(actor.id,inf.loc))
                    {
                        auditSecurityEvent(actor.id,"encrypted_file_access_denied",actor.device_id,
                            JsonHelper::createJson("file_url",inf.loc));
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","forbidden");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("403");
                        return 1;
                    }
                    File f;
                    if(!f.openFile(resolved.string(),false))
                    {
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","not_found");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("404");
                        return 1;
                    }
                    string data;
                    f.readAll(data);
                    inf.ctx["body"]=move(data);
                    inf.ctx["header"]=securityHeaders("application/octet-stream");
                    inf.ctx["code"]=string("200");
                    return 1;
                },
                k,
                inf
                );
                return 0;
            }
            else
            {
                inf.ctx["body"]=string("");
                inf.ctx["header"]=string("");
                inf.ctx["code"]=string("404 not found");
                return 1;
            }
            
        }
    );
    httpserver->setGlobalSolveFunction(
        [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                if(inf.type != "OPTIONS")
                {
                    if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                            return -2;
                    return 1;
                }
                return 1;
        }            
    );

    httpserver->setFunction("/api/files/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    inf.ctx["token"]=move(token);                    
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else 
            return -2;
    });
    httpserver->setFunction("/api/files/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :上传文件失败，token长度不合法或者没有带上头像文件");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :上传文件失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/files/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    const auto user=requestUser(inf);
                    auto failUpload=[&](const string &error)->int
                    {
                        lf->writeLog("username="+user.username+" :上传文件失败 "+error);
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error",error);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    };
                    if(user.id<=0 || inf.body.empty() || inf.body.size()>g_httpCfg.max_upload_bytes || !g_uploadStore)
                        return failUpload("上传文件失败，数据或大小不合法");
                    constexpr size_t legacyChunkBytes=2 * 1024 * 1024;
                    const size_t totalChunks=(inf.body.size()+legacyChunkBytes-1)/legacyChunkBytes;
                    const auto init=g_uploadStore->begin(user.id,totalChunks,inf.body.size());
                    if(!init.ok) return failUpload(init.error);
                    for(size_t index=0;index<totalChunks;++index)
                    {
                        const size_t offset=index*legacyChunkBytes;
                        const string chunkBytes=inf.body.substr(offset,min(legacyChunkBytes,inf.body.size()-offset));
                        const auto chunk=g_uploadStore->put(
                            user.id,init.uploadId,index,chunkBytes,sttveil::sha256Hex(chunkBytes));
                        if(!chunk.ok) return failUpload(chunk.error);
                    }
                    const auto complete=g_uploadStore->complete(user.id,init.uploadId);
                    if(!complete.ok) return failUpload(complete.error);
                    inf.ctx["body"]=JsonHelper::createJson("success",true,"file_url",complete.fileUrl);
                    inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                    inf.ctx["code"]=string("200");
                    inf.ctx["close"]=false;
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/files/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });

    httpserver->setFunction("/api/files/upload/init",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string cors=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","POST, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS") { k.sendBack("",cors); return 1; }
        if(inf.type!="POST" || !g_uploadStore) return -2;
        string authorization,totalChunksText,totalBytesText;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        JsonHelper::getValue(inf.body,totalChunksText,"value","total_chunks");
        JsonHelper::getValue(inf.body,totalBytesText,"value","total_size");
        const auto index=sessionIndexForBearer(authorization);
        const auto session=index?g_state.sessionSnapshot(*index):nullopt;
        long totalChunks=0,totalBytes=0;
        NumberStringConvertUtil::toLong(totalChunksText,totalChunks);
        NumberStringConvertUtil::toLong(totalBytesText,totalBytes);
        if(!session)
        {
            k.sendBack(JsonHelper::createJson("success",false,"error","token错误或已过期"),cors,"401");
            return 1;
        }
        const auto result=g_uploadStore->begin(session->id,
            totalChunks>0?static_cast<size_t>(totalChunks):0,
            totalBytes>0?static_cast<size_t>(totalBytes):0);
        if(!result.ok)
        {
            k.sendBack(JsonHelper::createJson("success",false,"error",result.error),cors,"400");
            return 1;
        }
        k.sendBack(JsonHelper::createJson("success",true,"upload_id",result.uploadId,
            "chunk_size",static_cast<long>(1024*1024)),cors,"200");
        return 1;
    });

    httpserver->setFunction("/api/files/upload/chunk",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string cors=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","POST, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type, x-upload-id, x-chunk-index, x-chunk-sha256",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS") { k.sendBack("",cors); return 1; }
        if(inf.type!="POST" || !g_uploadStore) return -2;
        string authorization,uploadId,indexText,hash;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        HttpStringUtil::get_value_header(inf.header,uploadId,"X-Upload-ID");
        HttpStringUtil::get_value_header(inf.header,indexText,"X-Chunk-Index");
        HttpStringUtil::get_value_header(inf.header,hash,"X-Chunk-SHA256");
        const auto sessionIndex=sessionIndexForBearer(authorization);
        const auto session=sessionIndex?g_state.sessionSnapshot(*sessionIndex):nullopt;
        long chunkIndex=-1;
        NumberStringConvertUtil::toLong(indexText,chunkIndex);
        if(!session)
        {
            k.sendBack(JsonHelper::createJson("success",false,"error","token错误或已过期"),cors,"401");
            return 1;
        }
        const auto result=g_uploadStore->put(session->id,uploadId,
            chunkIndex>=0?static_cast<size_t>(chunkIndex):static_cast<size_t>(-1),inf.body,hash);
        if(!result.ok)
        {
            k.sendBack(JsonHelper::createJson("success",false,"error",result.error),cors,"400");
            return 1;
        }
        k.sendBack(JsonHelper::createJson("success",true,"duplicate",result.duplicate,
            "received_chunks",static_cast<long>(result.receivedChunks)),cors,"200");
        return 1;
    });

    httpserver->setFunction("/api/files/upload/complete",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string cors=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","POST, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS") { k.sendBack("",cors); return 1; }
        if(inf.type!="POST" || !g_uploadStore) return -2;
        string authorization,uploadId;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        JsonHelper::getValue(inf.body,uploadId,"value","upload_id");
        const auto sessionIndex=sessionIndexForBearer(authorization);
        const auto session=sessionIndex?g_state.sessionSnapshot(*sessionIndex):nullopt;
        if(!session)
        {
            k.sendBack(JsonHelper::createJson("success",false,"error","token错误或已过期"),cors,"401");
            return 1;
        }
        const auto result=g_uploadStore->complete(session->id,uploadId);
        if(!result.ok)
        {
            k.sendBack(JsonHelper::createJson("success",false,"error",result.error),cors,"400");
            return 1;
        }
        k.sendBack(JsonHelper::createJson("success",true,"file_url",result.fileUrl),cors,"200");
        return 1;
    });

    httpserver->setFunction("/api/files/manage",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=securityHeaders();
        if(inf.type=="OPTIONS") return k.sendBack("",header)?1:-2;
        if((inf.type!="GET" && inf.type!="DELETE") || !g_uploadStore) return -2;
        string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization);
        const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),header,"401")?1:-2;
        if(inf.type=="DELETE")
        {
            string fileUrl; JsonHelper::getValue(inf.body,fileUrl,"value","file_url");
            string error;
            fileUrl=trimCopy(fileUrl);
            if(!g_uploadStore->removeOwnerFile(actor->id,fileUrl,error))
                return k.sendBack(JsonHelper::createJson("success",false,"error",error),header,error=="file_not_found"?"404":"400")?1:-2;
            if(SAConnection *grantCon=getConn())
            {
                try
                {
                    SACommand removeGrants(grantCon,"DELETE FROM t_file_grant WHERE file_url=:url");
                    removeGrants.Param("url").setAsString()=fileUrl.c_str();
                    removeGrants.Execute();
                    backPool(grantCon);
                }
                catch(SAException &e)
                {
                    if(lf) lf->writeLog("删除密文文件授权记录失败: "+string(e.ErrText().GetMultiByteChars()));
                    disconnectDB(grantCon);
                }
            }
            auditSecurityEvent(actor->id,"encrypted_file_deleted",actor->device_id,JsonHelper::createJson("file_url",fileUrl));
            return k.sendBack(JsonHelper::createJson("success",true,"file_url",trimCopy(fileUrl)),header,"200")?1:-2;
        }
        const auto files=g_uploadStore->listOwnerFiles(actor->id);
        string data="[ ]"; size_t total=0;
        for(const auto &file:files)
        {
            total+=file.bytes;
            data=JsonHelper::jsonAdd(data,JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson(
                "file_url",file.fileUrl,"bytes",static_cast<long>(file.bytes),"created_at",static_cast<long>(file.createdAtMs)))));
        }
        return k.sendBack(JsonHelper::createJson("success",true,"total_bytes",static_cast<long>(total),
            "file_count",static_cast<long>(files.size()),"max_bytes",static_cast<long>(g_httpCfg.max_storage_bytes_per_user),
            "max_files",static_cast<long>(g_httpCfg.max_files_per_user),"files",JsonHelper::toJsonArray(data)),header,"200")?1:-2;
    });

    httpserver->setFunction("/api/avatar/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    inf.ctx["token"]=move(token);                    
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else 
            return -2;
    });
    httpserver->setFunction("/api/avatar/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :换头像失败，token长度不合法或者没有带上头像文件");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :换头像失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/avatar/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    inf.ctx["ok"]=false;
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    //检查头像数据
                    int ret=detectImage(inf.body,g_httpCfg.max_avatar_bytes);
                    if(ret==-2)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :换头像失败，头像太大(>1mb)");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，头像太大(>1mb)"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    else if(ret ==-1)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :换头像失败，头像类型不合法(必须为png/jpeg/webp)");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，头像类型不合法(必须为png/jpeg/webp),请勿做一些肮脏的事情"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=true;
                        return 1;
                    }
                    
                    // 使用随机文件名，避免旧缓存覆盖和不同格式残留互相混淆。
                    string extension;
                    if(ret==0) extension=".png";
                    else if(ret==1) extension=".jpeg";
                    else extension=".webp";
                    const string oldAvatar=requestUser(inf).avatar_url;
                    const string filepath="/resources/avatars/"+
                        sttveil::makeOpaqueId("avatar_"+to_string(requestUser(inf).id)+"_")+extension;
                    const string diskPath="STTChat_Resources"+filepath;
                    File f;
                    bool ok=
                    f.openFile(diskPath,true,1,1024*1024) &&
                    f.lockMemory() &&
                    f.formatC() &&
                    f.writeC(inf.body.c_str(),0,inf.body.length()) &&
                    f.unlockMemory();
                    if(!ok)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :换头像失败，保存文件在本地失败");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    //把路径存入数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        std::error_code cleanupError;
                        std::filesystem::remove(diskPath,cleanupError);
                        lf->writeLog("username="+requestUser(inf).username+" :换头像失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                    SACommand cmd(con,
                        "UPDATE t_user "
                        "SET avatar_url = :path "
                        "WHERE id = :id"
                    );
                   
                    cmd.Param("path").setAsString() =filepath.c_str();
                    cmd.Param("id").setAsLong()=requestUser(inf).id;
                    cmd.Execute();
                    if(cmd.RowsAffected()!=1)
                    {
                        std::error_code cleanupError;
                        std::filesystem::remove(diskPath,cleanupError);
                        backPool(con);
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","换头像失败，用户状态已变化");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("409");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    //if (rows != 1)
                    //{
                    //    lf->writeLog("username="+requestUser(inf).username+" :换头像失败，没有行影响 id="+to_string(requestUser(inf).id));
                    //    backPool(con);
                    //    string res;
                    //    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，服务器错误"),res);
                    //    if(k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                    //        return 1;
                    //    else
                    //        return -2;
                    //}
                    
                    lf->writeLog("username="+requestUser(inf).username+" :换头像成功 新头像位置:"+filepath);
                    backPool(con);
                    if(oldAvatar!="/resources/avatars/default.png" && oldAvatar!=filepath)
                    {
                        std::filesystem::path oldResolved;
                        string oldError;
                        if(sttveil::secureResourcePath("STTChat_Resources",oldAvatar,
                            "/resources/avatars/",oldResolved,&oldError))
                        {
                            std::error_code cleanupError;
                            std::filesystem::remove(oldResolved,cleanupError);
                        }
                    }
                    //发回json
                    
                    string res;
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"avatar_url",filepath),res);
                    inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=true;
                        inf.ctx["filepath"]=move(filepath);
                        inf.ctx["username"]=requestUser(inf).username;
                        //inf.ctx["userinf_fd"]=move(userinf_fd);
                        return 1;
                    }
                    catch (SAException &e)
                    {
                        std::error_code cleanupError;
                        std::filesystem::remove(diskPath,cleanupError);
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :换头像失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :换头像失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","换头像失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/avatar/upload",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            if(any_cast<bool>(inf.ctx["ok"]))
            {
                changeUserAvatar(any_cast<string>(inf.ctx["username"]),any_cast<string>(inf.ctx["filepath"]));

            }
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    httpserver->setFunction("/api/user/profile",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="PATCH")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    //解析json
                    string username="";
                    JsonHelper::getValue(inf.body,username,"value","display_name");
                    
                    inf.ctx["username"]=move(username);
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else
            return -2;
    });
    httpserver->setFunction("/api/user/profile",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "PATCH")
        {
                    if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :改名失败，token长度不合法或没带上请求体");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
                    inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
                    //解析json
                    if(any_cast<string>(inf.ctx["username"])=="")
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :改名失败，数据不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :改名失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/user/profile",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "PATCH")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    inf.ctx["ok"]=false;
                    string displayName=sanitizeLabel(any_cast<string>(inf.ctx["username"]),64);
                    if(displayName.empty())
                    {
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","昵称不能为空");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("400");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    SAConnection *con=getConn();
                    if(!con)
                    {
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","database_unavailable");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("503");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                        SACommand cmd(con,"UPDATE t_user SET display_name=:n WHERE id=:u");
                        cmd.Param("n").setAsString()=displayName.c_str();
                        cmd.Param("u").setAsLong()=requestUser(inf).id;
                        cmd.Execute();
                        backPool(con);
                        inf.ctx["username"]=displayName;
                        inf.ctx["body"]=JsonHelper::createJson("success",true,"display_name",displayName);
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=true;
                        auditSecurityEvent(requestUser(inf).id,"display_name_changed",requestUser(inf).device_id);
                        return 1;
                    }
                    catch(SAException &e)
                    {
                        disconnectDB(con);
                        if(lf) lf->writeLog("修改昵称失败: "+string(e.ErrText().GetMultiByteChars()));
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","database_error");
                        inf.ctx["header"]=securityHeaders();
                        inf.ctx["code"]=string("500");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/user/profile",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "PATCH")
        {
            if(any_cast<bool>(inf.ctx["ok"]))
            {
                //修改内存
                changeDisplayName(requestUser(inf).id,any_cast<string>(inf.ctx["username"]));
            }
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    httpserver->setPathLimit("/api/auth/reauth/challenge",10,60);
    httpserver->setFunction("/api/auth/reauth/challenge",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
        if(inf.type!="POST") return -2;
        string authorization,purpose;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        JsonHelper::getValue(inf.body,purpose,"value","purpose");
        purpose=trimCopy(purpose);
        if(purpose!="change_password" && purpose!="delete_account")
            return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_purpose"),securityHeaders(),"400")?1:-2;
        const auto index=sessionIndexForBearer(authorization);
        const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
        if(!actor)
            return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
        const auto actorCopy=*actor;
        httpserver->putTask(
            [actorCopy,purpose](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string body; SAConnection *con=getConn();
                if(!con)
                {
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body);
                    inf.ctx["code"]=string("503");
                }
                else try
                {
                    SACommand cmd(con,
                        "SELECT password_kdf,password_iterations,password_salt,password_hash "
                        "FROM t_user WHERE id=:u");
                    cmd.Param("u").setAsLong()=actorCopy.id;
                    cmd.Execute();
                    if(!cmd.FetchNext()) throw SAException(0,"user_not_found");
                    PendingReauthChallenge challenge;
                    challenge.user_id=actorCopy.id;
                    challenge.username=actorCopy.username;
                    challenge.device_id=actorCopy.device_id;
                    challenge.purpose=purpose;
                    challenge.nonce=sttveil::randomBase64(32);
                    challenge.password_kdf=cmd.Field("password_kdf").asString().GetMultiByteChars();
                    challenge.password_iterations=cmd.Field("password_iterations").asLong();
                    challenge.password_salt=cmd.Field("password_salt").asString().GetMultiByteChars();
                    challenge.verifier_base64=cmd.Field("password_hash").asString().GetMultiByteChars();
                    challenge.expires_at_ms=static_cast<long>(sttveil::unixTimeMilliseconds()+120000);
                    if(challenge.nonce.empty() || challenge.password_kdf!="PBKDF2-HMAC-SHA256" ||
                       challenge.password_iterations<200000 || challenge.password_iterations>2000000 ||
                       !sttveil::isBase64DecodedSize(challenge.password_salt,16) ||
                       !sttveil::isBase64DecodedSize(challenge.verifier_base64,32))
                        throw SAException(0,"invalid_password_record");
                    backPool(con); con=nullptr;
                    {
                        lock_guard<mutex> lock(g_reauthChallengeMutex);
                        const long now=static_cast<long>(sttveil::unixTimeMilliseconds());
                        for(auto it=g_reauthChallenges.begin();it!=g_reauthChallenges.end();)
                        {
                            if(it->second.expires_at_ms<=now || it->second.user_id==actorCopy.id)
                                it=g_reauthChallenges.erase(it);
                            else ++it;
                        }
                        if(g_reauthChallenges.size()>=4096) g_reauthChallenges.erase(g_reauthChallenges.begin());
                        g_reauthChallenges[challenge.nonce]=challenge;
                    }
                    JsonHelper::jsonToUTF8(JsonHelper::createJson(
                        "success",true,"proof_version",1,"proof_alg","HMAC-SHA256",
                        "purpose",purpose,"nonce",challenge.nonce,
                        "expires_at",challenge.expires_at_ms,
                        "passwordHash",JsonHelper::toJsonArray(JsonHelper::createJson(
                            "kdf",challenge.password_kdf,"iterations",challenge.password_iterations,
                            "salt",challenge.password_salt))),body);
                    inf.ctx["code"]=string("200");
                }
                catch(SAException &e)
                {
                    if(con) disconnectDB(con);
                    if(lf) lf->writeLog("重认证挑战创建失败: "+string(e.ErrText().GetMultiByteChars()));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","reauth_challenge_failed"),body);
                    inf.ctx["code"]=string("500");
                }
                inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/auth/reauth/challenge",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]))?1:-2;
    });

    httpserver->setFunction("/api/messages",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string cors=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","GET, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS")
        {
            k.sendBack("",cors);
            return 1;
        }
        if(inf.type!="GET") return -2;
        httpserver->putTask(
            [](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string authorization,peer,beforeText,beforeIdText,limitText;
                HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
                HttpStringUtil::get_value_str(inf.para,peer,"peer");
                HttpStringUtil::get_value_str(inf.para,beforeText,"before");
                HttpStringUtil::get_value_str(inf.para,beforeIdText,"before_id");
                HttpStringUtil::get_value_str(inf.para,limitText,"limit");
                const auto sessionIndex=sessionIndexForBearer(authorization);
                const auto session=sessionIndex?g_state.sessionSnapshot(*sessionIndex):nullopt;
                long before=0,beforeId=0,limitRequested=0;
                NumberStringConvertUtil::toLong(beforeText,before);
                NumberStringConvertUtil::toLong(beforeIdText,beforeId);
                NumberStringConvertUtil::toLong(limitText,limitRequested);
                if(!session || peer.empty())
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(!session?"token错误或已过期":"缺少 peer");
                    return 1;
                }
                const long peerId=getUserId(peer);
                if(peerId<=0 || getRelationship(session->id,peerId)!=1)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(peerId<=0?"找不到该用户":"好友关系不存在");
                    return 1;
                }
                inf.ctx["ok"]=false;
                inf.ctx["user_id"]=session->id;
                inf.ctx["peer_id"]=peerId;
                inf.ctx["peer"]=peer;
                inf.ctx["before"]=before>0?before:static_cast<long>(sttveil::unixTimeMilliseconds()+1);
                inf.ctx["before_id"]=beforeId>0?beforeId:static_cast<long>(0x7fffffffffffffffL);
                inf.ctx["limit"]=static_cast<long>(sttveil::clampPageLimit(limitRequested,100,500));
                return 1;
            },k,inf);
        return 0;
    });

    httpserver->setFunction("/api/messages",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.ctx.count("error")) return 1;
        httpserver->putTask(
            [](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string dbErr;
                MYSQL *con=connectDBNative(dbErr);
                if(!con)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=dbErr.empty()?string("数据库连接失败"):dbErr;
                    return 1;
                }
                const long userId=any_cast<long>(inf.ctx["user_id"]);
                const long peerId=any_cast<long>(inf.ctx["peer_id"]);
                const long before=any_cast<long>(inf.ctx["before"]);
                const long beforeId=any_cast<long>(inf.ctx["before_id"]);
                const long limit=any_cast<long>(inf.ctx["limit"]);
                const string orderExpression="COALESCE(NULLIF(server_ts,0),ts)";
                const string sql=
                    "SELECT id,payload_json,"+orderExpression+" AS order_ts FROM t_message WHERE "
                    "((from_id="+to_string(userId)+" AND to_id="+to_string(peerId)+") OR "
                    "(from_id="+to_string(peerId)+" AND to_id="+to_string(userId)+")) AND ("+
                    orderExpression+"<"+to_string(before)+" OR ("+orderExpression+"="+to_string(before)+
                    " AND id<"+to_string(beforeId)+")) "
                    "ORDER BY order_ts DESC,id DESC LIMIT "+to_string(limit+1);
                if(mysql_query(con,sql.c_str())!=0)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(mysql_error(con));
                    mysql_close(con);
                    return 1;
                }
                MYSQL_RES *result=mysql_store_result(con);
                if(!result)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(mysql_error(con));
                    mysql_close(con);
                    return 1;
                }
                struct MessagePageRow { long id=0; long orderTs=0; string object; };
                vector<MessagePageRow> rows;
                MYSQL_ROW row;
                while((row=mysql_fetch_row(result))!=nullptr)
                {
                    unsigned long *lengths=mysql_fetch_lengths(result);
                    if(!row[1] || !lengths) continue;
                    string object=decodePayloadJsonStored(string(row[1],lengths[1]));
                    if(object.empty()) continue;
                    long rowId=0,orderTs=0;
                    if(row[0]) NumberStringConvertUtil::toLong(string(row[0],lengths[0]),rowId);
                    if(row[2]) NumberStringConvertUtil::toLong(string(row[2],lengths[2]),orderTs);
                    rows.push_back(MessagePageRow{rowId,orderTs,std::move(object)});
                }
                mysql_free_result(result);
                mysql_close(con);
                const bool hasMore=rows.size()>static_cast<size_t>(limit);
                if(hasMore) rows.resize(static_cast<size_t>(limit));
                reverse(rows.begin(),rows.end());
                string array="[";
                for(size_t i=0;i<rows.size();++i)
                {
                    if(i) array+=",";
                    array+=rows[i].object;
                }
                array+="]";
                const long nextBefore=rows.empty()?0:rows.front().orderTs;
                const long nextBeforeId=rows.empty()?0:rows.front().id;
                inf.ctx["ok"]=true;
                inf.ctx["body"]=JsonHelper::createJson(
                    "success",true,
                    "message",JsonHelper::toJsonArray(array),
                    "has_more",hasMore,
                    "next_before",nextBefore,
                    "next_before_id",nextBeforeId,
                    "limit",limit);
                return 1;
            },k,inf);
        return 0;
    });

    httpserver->setFunction("/api/messages",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        string body;
        if(inf.ctx.count("ok") && any_cast<bool>(inf.ctx["ok"])) body=any_cast<string>(inf.ctx["body"]);
        else body=JsonHelper::createJson("success",false,"error",inf.ctx.count("error")?any_cast<string>(inf.ctx["error"]):string("服务器错误"));
        string utf8;
        JsonHelper::jsonToUTF8(body,utf8);
        k.sendBack(utf8,HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","GET, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type",
            "Access-Control-Max-Age","86400"));
        return 1;
    });

    httpserver->setFunction("/api/groups",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
        }
        else if(inf.type=="GET" || inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    inf.ctx["token"]=move(token);
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return -2;
    });
    httpserver->setFunction("/api/groups",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="GET" || inf.type=="POST")
        {
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7)
            {
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                return -2;
            }
            inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7);
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)
            {
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                return -2;
            }
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/groups",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="GET")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    long ufd=any_cast<long>(inf.ctx["userinf_fd"]);
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                        SACommand cmd(con,
                        "SELECT g.id,g.name,g.owner_id,g.announcement,gm.role,gm.joined_at,COUNT(gm2.user_id) AS member_count "
                        "FROM t_group_member gm "
                        "JOIN t_group g ON gm.group_id=g.id "
                        "LEFT JOIN t_group_member gm2 ON gm2.group_id=g.id "
                        "WHERE gm.user_id=:uid "
                        "GROUP BY g.id,g.name,g.owner_id,g.announcement,gm.role,gm.joined_at "
                        "ORDER BY g.id DESC");
                        cmd.Param("uid").setAsLong() = requestUser(inf).id;
                        cmd.Execute();
                        string arr="[ ]";
                        while(cmd.FetchNext())
                        {
                            long gid=cmd.Field("id").asLong();
                            string gname=cmd.Field("name").asString().GetMultiByteChars();
                            long owner=cmd.Field("owner_id").asLong();
                            long epoch=getGroupEpoch(gid);
                            long member_count=cmd.Field("member_count").asLong();
                            string announcement=cmd.Field("announcement").asString().GetMultiByteChars();
                            string myRole=cmd.Field("role").asString().GetMultiByteChars();
                            string joinedAt=cmd.Field("joined_at").asString().GetMultiByteChars();
                            const auto owner_info=getInf(owner);
                            const string owner_name=owner_info.username;
                            const bool canManage=(myRole=="owner" || myRole=="admin");
                            arr=JsonHelper::jsonAdd(arr,JsonHelper::createArray(JsonHelper::toJsonArray(
                                JsonHelper::createJson("id",gid,"name",gname,"owner_id",owner,"owner_username",owner_name,
                                    "is_owner",owner==requestUser(inf).id,"can_invite",canManage,
                                    "can_manage",canManage,"my_role",myRole,"announcement",announcement,
                                    "joined_at",joinedAt,"member_count",member_count,"key_epoch",epoch)
                            )));
                        }
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"groups",JsonHelper::toJsonArray(arr)),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    catch(SAException &e)
                    {
                        lf->writeLog("groups 查询失败，SQL错误 native="+to_string(e.ErrNativeCode())+" err="+string(e.ErrText().GetMultiByteChars()));
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                },
                k,
                inf
            );
            return 0;
        }
        if(inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    long ufd=any_cast<long>(inf.ctx["userinf_fd"]);
                    string name,members_csv;
                    JsonHelper::getValue(inf.body,name,"value","name");
                    JsonHelper::getValue(inf.body,members_csv,"value","members_csv");
                    name=trimCopy(name);
                    if(name.empty() || name.size()>128)
                    {
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error",name.empty()?"群名称不能为空":"群名称过长"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    bool transactionOpen=false;
                    try
                    {
                        SACommand beginTx(con,"START TRANSACTION");
                        beginTx.Execute();
                        transactionOpen=true;

                        SACommand ins(con,
                        "INSERT INTO t_group(name,owner_id) VALUES(:n,:o)");
                        ins.Param("n").setAsString() = name.c_str();
                        ins.Param("o").setAsLong() = requestUser(inf).id;
                        ins.Execute();
                        while (ins.FetchNext()) {}

                        SACommand idCmd(con,"SELECT LAST_INSERT_ID()");
                        idCmd.Execute();
                        if(!idCmd.FetchNext()) throw SAException(0,"group id read failed");
                        long gid=idCmd.Field(1).asLong();

                        SACommand insOwner(con,
                        "INSERT INTO t_group_member(group_id,user_id,role) VALUES(:g,:u,:r)");
                        insOwner.Param("g").setAsLong() = gid;
                        insOwner.Param("u").setAsLong() = requestUser(inf).id;
                        insOwner.Param("r").setAsString() = "owner";
                        insOwner.Execute();
                        if(insOwner.RowsAffected()!=1) throw SAException(0,"owner membership insert failed");

                        // v0.9.0: 建群只创建群主。其他用户必须通过待接受邀请加入，
                        // 避免“创建群时直接塞人”绕过受邀者同意。
                        unordered_set<long> pushIds;
                        const long ownerId=requestUser(inf).id;
                        pushIds.insert(ownerId);
                        (void)members_csv;
                        SACommand commitTx(con,"COMMIT");
                        commitTx.Execute();
                        transactionOpen=false;
                        backPool(con);

                        {
                            lock_guard<recursive_mutex> lock(g_state.mutex);
                            idToGroup.insert_or_assign(gid,GroupInfo{gid,name,requestUser(inf).id,1});
                        }
                        for(auto uid:pushIds) addGroupMemberMem(gid,uid);
                        for(auto uid:pushIds)
                        {
                            sendToUser(uid,"{ \"type\": \"groups_refresh\" }");
                        }

                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"group_id",gid,"key_epoch",1),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    catch(SAException &e)
                    {
                        if(transactionOpen)
                        {
                            try { SACommand rollbackTx(con,"ROLLBACK"); rollbackTx.Execute(); } catch(...) {}
                        }
                        long native = e.ErrNativeCode();
                        string err = e.ErrText().GetMultiByteChars();
                        lf->writeLog("username=" + requestUser(inf).username + " :创建群失败，SQL错误 native=" + to_string(native) + " err=" + err);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","创建群失败"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/groups",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="GET"||inf.type=="POST")
        {
            if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                return -2;
            return 1;
        }
        return 1;
    });

    httpserver->setFunction("/api/groups/invite",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
        if(inf.type!="POST") return -2;
        string authorization;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization);
        const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
        string gidText,username;
        JsonHelper::getValue(inf.body,gidText,"value","group_id");
        JsonHelper::getValue(inf.body,username,"value","username");
        long gid=-1; NumberStringConvertUtil::toLong(gidText,gid);
        username=trimCopy(username);
        const long uid=getUserId(username);
        if(gid<=0 || uid<=0) return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_request"),securityHeaders(),"400")?1:-2;
        const auto actorCopy=*actor;
        httpserver->putTask(
            [actorCopy,gid,uid,username](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string body; SAConnection *con=getConn(); bool tx=false;
                if(!con)
                {
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body);
                    inf.ctx["code"]=string("503");
                }
                else try
                {
                    SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
                    SACommand group(con,"SELECT g.owner_id,g.name,gm.role FROM t_group g JOIN t_group_member gm ON gm.group_id=g.id AND gm.user_id=:a WHERE g.id=:g FOR UPDATE");
                    group.Param("a").setAsLong()=actorCopy.id; group.Param("g").setAsLong()=gid; group.Execute();
                    if(!group.FetchNext()) throw SAException(0,"group_not_found");
                    const string actorRole=group.Field("role").asString().GetMultiByteChars();
                    const string groupName=group.Field("name").asString().GetMultiByteChars();
                    if(actorRole!="owner" && actorRole!="admin") throw SAException(0,"manager_required");
                    if(uid==actorCopy.id) throw SAException(0,"already_member");
                    if(getRelationship(actorCopy.id,uid)!=1) throw SAException(0,"friend_required");
                    SACommand member(con,"SELECT 1 FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE");
                    member.Param("g").setAsLong()=gid; member.Param("u").setAsLong()=uid; member.Execute();
                    if(member.FetchNext()) throw SAException(0,"already_member");
                    const long now=static_cast<long>(sttveil::unixTimeMilliseconds());
                    SACommand expire(con,"UPDATE t_group_invitation SET status='expired',responded_at=:n WHERE group_id=:g AND invitee_id=:u AND status='pending' AND expires_at<=:n");
                    expire.Param("n").setAsLong()=now; expire.Param("g").setAsLong()=gid; expire.Param("u").setAsLong()=uid; expire.Execute();
                    SACommand pending(con,"SELECT id,expires_at FROM t_group_invitation WHERE group_id=:g AND invitee_id=:u AND status='pending' AND expires_at>:n ORDER BY id DESC LIMIT 1 FOR UPDATE");
                    pending.Param("g").setAsLong()=gid; pending.Param("u").setAsLong()=uid; pending.Param("n").setAsLong()=now; pending.Execute();
                    long inviteId=0,expiresAt=now+7L*24L*60L*60L*1000L;
                    bool created=false;
                    if(pending.FetchNext())
                    {
                        inviteId=pending.Field("id").asLong();
                        expiresAt=pending.Field("expires_at").asLong();
                    }
                    else
                    {
                        SACommand ins(con,"INSERT INTO t_group_invitation(group_id,inviter_id,invitee_id,status,created_at,expires_at) VALUES(:g,:a,:u,'pending',:n,:e)");
                        ins.Param("g").setAsLong()=gid; ins.Param("a").setAsLong()=actorCopy.id; ins.Param("u").setAsLong()=uid;
                        ins.Param("n").setAsLong()=now; ins.Param("e").setAsLong()=expiresAt; ins.Execute();
                        SACommand id(con,"SELECT LAST_INSERT_ID()"); id.Execute();
                        if(!id.FetchNext()) throw SAException(0,"invite_id_failed");
                        inviteId=id.Field(1).asLong(); created=true;
                    }
                    SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con); con=nullptr;
                    sendToUser(uid,JsonHelper::createJson("type","group_invitation_received","invite_id",inviteId,
                        "group_id",gid,"group_name",groupName,"inviter",actorCopy.username,"expires_at",expiresAt));
                    auditSecurityEvent(actorCopy.id,"group_invitation_sent",actorCopy.device_id,
                        JsonHelper::createJson("group_id",gid,"invitee",username));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status",created?"pending":"already_pending",
                        "invite_id",inviteId,"group_id",gid,"username",username,"expires_at",expiresAt),body);
                    inf.ctx["code"]=string("200");
                }
                catch(SAException &e)
                {
                    if(tx){ try{ SACommand rollback(con,"ROLLBACK"); rollback.Execute(); }catch(...){} }
                    if(con) disconnectDB(con);
                    const string err=e.ErrText().GetMultiByteChars();
                    string publicError="invite_failed"; string code="409";
                    if(err=="group_not_found"){ publicError="group_not_found"; code="404"; }
                    else if(err=="manager_required"){ publicError="manager_required"; code="403"; }
                    else if(err=="friend_required") publicError="friend_required";
                    else if(err=="already_member") publicError="already_member";
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error",publicError),body);
                    inf.ctx["code"]=code;
                }
                inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders();
                return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/groups/invite",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]))?1:-2;
    });

    httpserver->setFunction("/api/groups/invitations",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
        if(inf.type!="GET") return -2;
        string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization); const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
        const auto actorCopy=*actor;
        httpserver->putTask(
            [actorCopy](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string body,data="[ ]"; SAConnection *con=getConn();
                if(!con)
                {
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body);
                    inf.ctx["code"]=string("503");
                }
                else try
                {
                    const long now=static_cast<long>(sttveil::unixTimeMilliseconds());
                    SACommand expire(con,"UPDATE t_group_invitation SET status='expired',responded_at=:n WHERE invitee_id=:u AND status='pending' AND expires_at<=:n");
                    expire.Param("n").setAsLong()=now; expire.Param("u").setAsLong()=actorCopy.id; expire.Execute();
                    SACommand cmd(con,
                        "SELECT gi.id,gi.group_id,g.name,gi.inviter_id,u.username,COALESCE(NULLIF(u.display_name,''),u.username) AS inviter_name,gi.created_at,gi.expires_at "
                        "FROM t_group_invitation gi JOIN t_group g ON g.id=gi.group_id JOIN t_user u ON u.id=gi.inviter_id "
                        "WHERE gi.invitee_id=:u AND gi.status='pending' AND gi.expires_at>:n ORDER BY gi.created_at DESC LIMIT 100");
                    cmd.Param("u").setAsLong()=actorCopy.id; cmd.Param("n").setAsLong()=now; cmd.Execute();
                    while(cmd.FetchNext())
                    {
                        data=JsonHelper::jsonAdd(data,JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson(
                            "invite_id",cmd.Field("id").asLong(),"group_id",cmd.Field("group_id").asLong(),
                            "group_name",string(cmd.Field("name").asString().GetMultiByteChars()),
                            "inviter",string(cmd.Field("username").asString().GetMultiByteChars()),
                            "inviter_name",string(cmd.Field("inviter_name").asString().GetMultiByteChars()),
                            "created_at",cmd.Field("created_at").asLong(),"expires_at",cmd.Field("expires_at").asLong()))));
                    }
                    backPool(con); con=nullptr;
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"invitations",JsonHelper::toJsonArray(data)),body);
                    inf.ctx["code"]=string("200");
                }
                catch(SAException &e)
                {
                    if(con) disconnectDB(con);
                    if(lf) lf->writeLog("群邀请列表查询失败: "+string(e.ErrText().GetMultiByteChars()));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_error"),body);
                    inf.ctx["code"]=string("500");
                }
                inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/groups/invitations",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]))?1:-2;
    });

    auto registerInvitationAction=[&](const string &path,const bool accept)
    {
        httpserver->setFunction(path,[accept](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
        {
            if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
            if(inf.type!="POST") return -2;
            string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
            const auto index=sessionIndexForBearer(authorization); const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
            if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
            string inviteText; JsonHelper::getValue(inf.body,inviteText,"value","invite_id");
            long inviteId=-1; NumberStringConvertUtil::toLong(inviteText,inviteId);
            if(inviteId<=0) return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_request"),securityHeaders(),"400")?1:-2;
            const auto actorCopy=*actor;
            httpserver->putTask(
                [actorCopy,inviteId,accept](HttpServerFDHandler&,HttpRequestInformation &inf)->int
                {
                    string body; SAConnection *con=getConn(); bool tx=false; long gid=0,epoch=1; bool added=false;
                    if(!con)
                    {
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body);
                        inf.ctx["code"]=string("503");
                    }
                    else try
                    {
                        SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
                        SACommand invite(con,
                            "SELECT gi.group_id,gi.inviter_id,gi.status,gi.expires_at,g.name,g.key_epoch "
                            "FROM t_group_invitation gi JOIN t_group g ON g.id=gi.group_id "
                            "WHERE gi.id=:i AND gi.invitee_id=:u FOR UPDATE");
                        invite.Param("i").setAsLong()=inviteId; invite.Param("u").setAsLong()=actorCopy.id; invite.Execute();
                        if(!invite.FetchNext()) throw SAException(0,"invitation_not_found");
                        gid=invite.Field("group_id").asLong();
                        const string status=invite.Field("status").asString().GetMultiByteChars();
                        const long expires=invite.Field("expires_at").asLong();
                        epoch=max<long>(1,invite.Field("key_epoch").asLong());
                        const long now=static_cast<long>(sttveil::unixTimeMilliseconds());
                        if(status!="pending") throw SAException(0,"invitation_not_pending");
                        if(expires<=now)
                        {
                            SACommand expired(con,"UPDATE t_group_invitation SET status='expired',responded_at=:n WHERE id=:i");
                            expired.Param("n").setAsLong()=now; expired.Param("i").setAsLong()=inviteId; expired.Execute();
                            SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con); con=nullptr;
                            throw SAException(0,"invitation_expired");
                        }
                        if(accept)
                        {
                            SACommand member(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE");
                            member.Param("g").setAsLong()=gid; member.Param("u").setAsLong()=actorCopy.id; member.Execute();
                            if(!member.FetchNext())
                            {
                                SACommand add(con,"INSERT INTO t_group_member(group_id,user_id,role) VALUES(:g,:u,'member')");
                                add.Param("g").setAsLong()=gid; add.Param("u").setAsLong()=actorCopy.id; add.Execute();
                                SACommand bump(con,"UPDATE t_group SET key_epoch=key_epoch+1 WHERE id=:g");
                                bump.Param("g").setAsLong()=gid; bump.Execute();
                                SACommand readEpoch(con,"SELECT key_epoch FROM t_group WHERE id=:g");
                                readEpoch.Param("g").setAsLong()=gid; readEpoch.Execute();
                                if(!readEpoch.FetchNext()) throw SAException(0,"epoch_read_failed");
                                epoch=max<long>(1,readEpoch.Field("key_epoch").asLong()); added=true;
                            }
                        }
                        SACommand update(con,"UPDATE t_group_invitation SET status=:s,responded_at=:n WHERE id=:i");
                        update.Param("s").setAsString()=(accept?"accepted":"rejected");
                        update.Param("n").setAsLong()=now; update.Param("i").setAsLong()=inviteId; update.Execute();
                        SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con); con=nullptr;
                        if(accept && added)
                        {
                            { lock_guard<recursive_mutex> lock(g_state.mutex); auto it=idToGroup.find(gid); if(it!=idToGroup.end()) it->second.key_epoch=epoch; }
                            addGroupMemberMem(gid,actorCopy.id); notifyGroupMemberAdded(gid,actorCopy.id,epoch);
                        }
                        sendToUser(actorCopy.id,JsonHelper::createJson("type","group_invitation_updated","invite_id",inviteId,
                            "status",accept?"accepted":"rejected","group_id",gid));
                        auditSecurityEvent(actorCopy.id,accept?"group_invitation_accepted":"group_invitation_rejected",actorCopy.device_id,
                            JsonHelper::createJson("group_id",gid,"invite_id",inviteId));
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status",accept?"accepted":"rejected",
                            "group_id",gid,"key_epoch",epoch),body); inf.ctx["code"]=string("200");
                    }
                    catch(SAException &e)
                    {
                        if(tx){ try{ SACommand rollback(con,"ROLLBACK"); rollback.Execute(); }catch(...){} }
                        if(con) disconnectDB(con);
                        const string err=e.ErrText().GetMultiByteChars(); string code="409";
                        if(err=="invitation_not_found") code="404";
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error",err),body); inf.ctx["code"]=code;
                    }
                    inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); return 1;
                },k,inf);
            return 0;
        });
        httpserver->setFunction(path,[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
        {
            return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]))?1:-2;
        });
    };
    registerInvitationAction("/api/groups/invitations/accept",true);
    registerInvitationAction("/api/groups/invitations/reject",false);

    httpserver->setFunction("/api/groups/transfer",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
        if(inf.type!="POST") return -2;
        string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization); const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
        string gidText,username; JsonHelper::getValue(inf.body,gidText,"value","group_id"); JsonHelper::getValue(inf.body,username,"value","username");
        long gid=-1; NumberStringConvertUtil::toLong(gidText,gid); const long target=getUserId(trimCopy(username));
        if(gid<=0 || target<=0) return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_request"),securityHeaders(),"400")?1:-2;
        const auto actorCopy=*actor;
        httpserver->putTask(
            [actorCopy,gid,target,username](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string body; SAConnection *con=getConn(); bool tx=false; long epoch=1;
                if(!con){ JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body); inf.ctx["code"]=string("503"); }
                else try
                {
                    SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
                    SACommand group(con,"SELECT owner_id,key_epoch FROM t_group WHERE id=:g FOR UPDATE"); group.Param("g").setAsLong()=gid; group.Execute();
                    if(!group.FetchNext()) throw SAException(0,"group_not_found");
                    if(group.Field("owner_id").asLong()!=actorCopy.id) throw SAException(0,"owner_required");
                    if(target==actorCopy.id) throw SAException(0,"already_owner");
                    SACommand member(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE"); member.Param("g").setAsLong()=gid; member.Param("u").setAsLong()=target; member.Execute();
                    if(!member.FetchNext()) throw SAException(0,"target_not_member");
                    SACommand oldRole(con,"UPDATE t_group_member SET role='member' WHERE group_id=:g AND user_id=:u"); oldRole.Param("g").setAsLong()=gid; oldRole.Param("u").setAsLong()=actorCopy.id; oldRole.Execute();
                    SACommand newRole(con,"UPDATE t_group_member SET role='owner' WHERE group_id=:g AND user_id=:u"); newRole.Param("g").setAsLong()=gid; newRole.Param("u").setAsLong()=target; newRole.Execute();
                    SACommand update(con,"UPDATE t_group SET owner_id=:u,key_epoch=key_epoch+1 WHERE id=:g"); update.Param("u").setAsLong()=target; update.Param("g").setAsLong()=gid; update.Execute();
                    SACommand read(con,"SELECT key_epoch FROM t_group WHERE id=:g"); read.Param("g").setAsLong()=gid; read.Execute(); if(!read.FetchNext()) throw SAException(0,"epoch_read_failed"); epoch=read.Field("key_epoch").asLong();
                    SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con); con=nullptr;
                    { lock_guard<recursive_mutex> lock(g_state.mutex); auto it=idToGroup.find(gid); if(it!=idToGroup.end()){ it->second.owner_id=target; it->second.key_epoch=epoch; } }
                    unordered_set<long> members; { lock_guard<recursive_mutex> lock(g_state.mutex); auto it=groupMembers.find(gid); if(it!=groupMembers.end()) members=it->second; }
                    const string event=JsonHelper::createJson("type","group_owner_changed","group_id",gid,"owner_id",target,"owner_username",trimCopy(username),"key_epoch",epoch);
                    for(long uid:members){ sendToUser(uid,event); sendToUser(uid,"{ \"type\": \"groups_refresh\" }"); }
                    auditSecurityEvent(actorCopy.id,"group_owner_transferred",actorCopy.device_id,JsonHelper::createJson("group_id",gid,"new_owner",trimCopy(username)));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"group_id",gid,"owner_username",trimCopy(username),"key_epoch",epoch),body); inf.ctx["code"]=string("200");
                }
                catch(SAException &e)
                {
                    if(tx){ try{ SACommand rollback(con,"ROLLBACK"); rollback.Execute(); }catch(...){} } if(con) disconnectDB(con);
                    const string err=e.ErrText().GetMultiByteChars(); string code=(err=="owner_required")?"403":((err=="group_not_found")?"404":"409");
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error",err),body); inf.ctx["code"]=code;
                }
                inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/groups/transfer",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    { return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]))?1:-2; });

    httpserver->setFunction("/api/groups/disband",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
        if(inf.type!="POST") return -2;
        string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization); const auto actor=index?g_state.sessionSnapshot(*index):nullopt;
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
        string gidText; JsonHelper::getValue(inf.body,gidText,"value","group_id"); long gid=-1; NumberStringConvertUtil::toLong(gidText,gid);
        if(gid<=0) return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_request"),securityHeaders(),"400")?1:-2;
        const auto actorCopy=*actor;
        httpserver->putTask(
            [actorCopy,gid](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string body; SAConnection *con=getConn(); bool tx=false; vector<long> members;
                if(!con){ JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body); inf.ctx["code"]=string("503"); }
                else try
                {
                    SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
                    SACommand group(con,"SELECT owner_id FROM t_group WHERE id=:g FOR UPDATE"); group.Param("g").setAsLong()=gid; group.Execute();
                    if(!group.FetchNext()) throw SAException(0,"group_not_found");
                    if(group.Field("owner_id").asLong()!=actorCopy.id) throw SAException(0,"owner_required");
                    SACommand list(con,"SELECT user_id FROM t_group_member WHERE group_id=:g FOR UPDATE"); list.Param("g").setAsLong()=gid; list.Execute(); while(list.FetchNext()) members.push_back(list.Field("user_id").asLong());
                    SACommand inv(con,"DELETE FROM t_group_invitation WHERE group_id=:g"); inv.Param("g").setAsLong()=gid; inv.Execute();
                    SACommand grants(con,"DELETE FROM t_file_grant WHERE scope_type='group' AND scope_id=:g"); grants.Param("g").setAsLong()=gid; grants.Execute();
                    SACommand msg(con,"DELETE FROM t_group_message WHERE group_id=:g"); msg.Param("g").setAsLong()=gid; msg.Execute();
                    SACommand mem(con,"DELETE FROM t_group_member WHERE group_id=:g"); mem.Param("g").setAsLong()=gid; mem.Execute();
                    SACommand del(con,"DELETE FROM t_group WHERE id=:g"); del.Param("g").setAsLong()=gid; del.Execute();
                    SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con); con=nullptr;
                    removeGroupMem(gid); notifyGroupDeleted(gid,members,"disbanded");
                    auditSecurityEvent(actorCopy.id,"group_disbanded",actorCopy.device_id,JsonHelper::createJson("group_id",gid));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"group_id",gid),body); inf.ctx["code"]=string("200");
                }
                catch(SAException &e)
                {
                    if(tx){ try{ SACommand rollback(con,"ROLLBACK"); rollback.Execute(); }catch(...){} } if(con) disconnectDB(con);
                    const string err=e.ErrText().GetMultiByteChars(); string code=(err=="owner_required")?"403":((err=="group_not_found")?"404":"500");
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error",err),body); inf.ctx["code"]=code;
                }
                inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/groups/disband",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    { return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]))?1:-2; });

    httpserver->setFunction("/api/groups/settings",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=securityHeaders();
        if(inf.type=="OPTIONS") return k.sendBack("",header)?1:-2;
        if(inf.type!="PATCH" && inf.type!="POST") return -2;
        httpserver->putTask([header](HttpServerFDHandler& k,HttpRequestInformation& inf)->int {
            string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
            const auto index=sessionIndexForBearer(authorization);
            const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
            if(!actor){ k.sendBack(JsonHelper::createJson("success",false,"error","token错误"),header,"401"); return 1; }
            string gidText,announcement;
            JsonHelper::getValue(inf.body,gidText,"value","group_id");
            JsonHelper::getValue(inf.body,announcement,"value","announcement");
            long gid=0; NumberStringConvertUtil::toLong(gidText,gid);
            announcement=sanitizeLabel(announcement,512);
            if(gid<=0){ k.sendBack(JsonHelper::createJson("success",false,"error","参数错误"),header,"400"); return 1; }
            SAConnection *con=getConn(); if(!con){ k.sendBack(JsonHelper::createJson("success",false,"error","服务器错误"),header,"503"); return 1; }
            try{
                SACommand role(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u");
                role.Param("g").setAsLong()=gid; role.Param("u").setAsLong()=actor->id; role.Execute();
                if(!role.FetchNext()){ backPool(con); k.sendBack(JsonHelper::createJson("success",false,"error","无权限"),header,"403"); return 1; }
                const string currentRole=role.Field("role").asString().GetMultiByteChars();
                if(currentRole!="owner" && currentRole!="admin"){ backPool(con); k.sendBack(JsonHelper::createJson("success",false,"error","需要管理员权限"),header,"403"); return 1; }
                SACommand update(con,"UPDATE t_group SET announcement=:a WHERE id=:g");
                update.Param("a").setAsString()=announcement.c_str(); update.Param("g").setAsLong()=gid; update.Execute();
                backPool(con);
                const string event=JsonHelper::createJson("type","group_settings_changed","group_id",gid,"announcement",announcement);
                for(long uid:groupMemberIdsSnapshot(gid)) sendToUser(uid,event);
                auditSecurityEvent(actor->id,"group_announcement_changed",actor->device_id,JsonHelper::createJson("group_id",gid));
                k.sendBack(JsonHelper::createJson("success",true,"announcement",announcement),header,"200");
            }catch(SAException &e){ disconnectDB(con); if(lf) lf->writeLog("group settings failed: "+string(e.ErrText().GetMultiByteChars())); k.sendBack(JsonHelper::createJson("success",false,"error","服务器错误"),header,"500"); }
            return 1;
        },k,inf); return 0;
    });

    httpserver->setFunction("/api/groups/role",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=securityHeaders();
        if(inf.type=="OPTIONS") return k.sendBack("",header)?1:-2;
        if(inf.type!="POST") return -2;
        httpserver->putTask([header](HttpServerFDHandler& k,HttpRequestInformation& inf)->int {
            string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
            const auto index=sessionIndexForBearer(authorization);
            const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
            if(!actor){ k.sendBack(JsonHelper::createJson("success",false,"error","token错误"),header,"401"); return 1; }
            string gidText,username,newRole;
            JsonHelper::getValue(inf.body,gidText,"value","group_id"); JsonHelper::getValue(inf.body,username,"value","username"); JsonHelper::getValue(inf.body,newRole,"value","role");
            long gid=0; NumberStringConvertUtil::toLong(gidText,gid); const long target=getUserId(trimCopy(username));
            if(gid<=0 || target<=0 || (newRole!="admin" && newRole!="member")){ k.sendBack(JsonHelper::createJson("success",false,"error","参数错误"),header,"400"); return 1; }
            SAConnection *con=getConn(); if(!con){ k.sendBack(JsonHelper::createJson("success",false,"error","服务器错误"),header,"503"); return 1; }
            bool tx=false;
            try{
                SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
                SACommand group(con,"SELECT owner_id,key_epoch FROM t_group WHERE id=:g FOR UPDATE"); group.Param("g").setAsLong()=gid; group.Execute();
                if(!group.FetchNext() || group.Field("owner_id").asLong()!=actor->id) throw SAException(0,"owner_required");
                if(target==actor->id) throw SAException(0,"cannot_change_owner_role");
                SACommand update(con,"UPDATE t_group_member SET role=:r WHERE group_id=:g AND user_id=:u AND role<>'owner'");
                update.Param("r").setAsString()=newRole.c_str(); update.Param("g").setAsLong()=gid; update.Param("u").setAsLong()=target; update.Execute();
                if(update.RowsAffected()!=1) throw SAException(0,"member_not_found");
                SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con);
                const string event=JsonHelper::createJson("type","group_role_changed","group_id",gid,"username",trimCopy(username),"role",newRole);
                for(long uid:groupMemberIdsSnapshot(gid)) sendToUser(uid,event);
                auditSecurityEvent(actor->id,"group_role_changed",actor->device_id,JsonHelper::createJson("group_id",gid,"target",target,"role",newRole));
                k.sendBack(JsonHelper::createJson("success",true,"role",newRole),header,"200");
            }catch(SAException &e){ if(tx){ try{SACommand rollback(con,"ROLLBACK");rollback.Execute();}catch(...){}} disconnectDB(con); const string err=e.ErrText().GetMultiByteChars(); const bool denied=err.find("owner_required")!=string::npos; k.sendBack(JsonHelper::createJson("success",false,"error",denied?"仅群主可设置管理员":"成员不存在"),header,denied?"403":"409"); }
            return 1;
        },k,inf); return 0;
    });

    httpserver->setFunction("/api/groups/mute",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=securityHeaders();
        if(inf.type=="OPTIONS") return k.sendBack("",header)?1:-2;
        if(inf.type!="POST") return -2;
        httpserver->putTask([header](HttpServerFDHandler& k,HttpRequestInformation& inf)->int {
            string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
            const auto index=sessionIndexForBearer(authorization);
            const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
            if(!actor){ k.sendBack(JsonHelper::createJson("success",false,"error","token错误"),header,"401"); return 1; }
            string gidText,username,untilText;
            JsonHelper::getValue(inf.body,gidText,"value","group_id"); JsonHelper::getValue(inf.body,username,"value","username"); JsonHelper::getValue(inf.body,untilText,"value","muted_until");
            long gid=0,until=0; NumberStringConvertUtil::toLong(gidText,gid); NumberStringConvertUtil::toLong(untilText,until); const long target=getUserId(trimCopy(username));
            const long nowMs=static_cast<long>(sttveil::unixTimeMilliseconds());
            if(until<0 || until>nowMs+30L*24L*60L*60L*1000L){ k.sendBack(JsonHelper::createJson("success",false,"error","禁言时间无效"),header,"400"); return 1; }
            SAConnection *con=getConn(); if(!con){ k.sendBack(JsonHelper::createJson("success",false,"error","服务器错误"),header,"503"); return 1; }
            try{
                SACommand role(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u"); role.Param("g").setAsLong()=gid; role.Param("u").setAsLong()=actor->id; role.Execute();
                if(!role.FetchNext()){ backPool(con); k.sendBack(JsonHelper::createJson("success",false,"error","无权限"),header,"403"); return 1; }
                const string actorRole=role.Field("role").asString().GetMultiByteChars();
                if(actorRole!="owner" && actorRole!="admin"){ backPool(con); k.sendBack(JsonHelper::createJson("success",false,"error","需要管理员权限"),header,"403"); return 1; }
                SACommand targetRole(con,"SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u"); targetRole.Param("g").setAsLong()=gid; targetRole.Param("u").setAsLong()=target; targetRole.Execute();
                if(!targetRole.FetchNext()){ backPool(con); k.sendBack(JsonHelper::createJson("success",false,"error","成员不存在"),header,"404"); return 1; }
                const string tr=targetRole.Field("role").asString().GetMultiByteChars();
                if(tr=="owner" || (actorRole=="admin" && tr=="admin")){ backPool(con); k.sendBack(JsonHelper::createJson("success",false,"error","不能禁言该成员"),header,"403"); return 1; }
                SACommand update(con,"UPDATE t_group_member SET muted_until=:m WHERE group_id=:g AND user_id=:u"); update.Param("m").setAsLong()=until; update.Param("g").setAsLong()=gid; update.Param("u").setAsLong()=target; update.Execute();
                backPool(con);
                sendToUser(target,JsonHelper::createJson("type","group_mute_changed","group_id",gid,"muted_until",until));
                auditSecurityEvent(actor->id,"group_mute_changed",actor->device_id,JsonHelper::createJson("group_id",gid,"target",target,"muted_until",until));
                k.sendBack(JsonHelper::createJson("success",true,"muted_until",until),header,"200");
            }catch(SAException &e){ disconnectDB(con); if(lf) lf->writeLog("group mute failed: "+string(e.ErrText().GetMultiByteChars())); k.sendBack(JsonHelper::createJson("success",false,"error","服务器错误"),header,"500"); }
            return 1;
        },k,inf); return 0;
    });

    httpserver->setFunction("/api/groups/remove",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","POST, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type, x-filename",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS")
        {
            k.sendBack("",header);
            return 1;
        }
        if(inf.type!="POST") return -2;
        httpserver->putTask(
            [header](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                string authorization;
                HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
                const auto index=sessionIndexForBearer(authorization);
                const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
                if(!actor)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","token错误"),header);
                    return 1;
                }

                string gidText,username;
                JsonHelper::getValue(inf.body,gidText,"value","group_id");
                JsonHelper::getValue(inf.body,username,"value","username");
                username=trimCopy(username);
                long gid=-1;
                NumberStringConvertUtil::toLong(gidText,gid);
                const long uid=getUserId(username);
                if(gid<=0 || uid<=0)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","参数错误"),header,"400");
                    return 1;
                }

                const auto mutation=removeGroupMemberAuthorized(gid,actor->id,uid);
                if(!mutation.ok)
                {
                    lf->writeLog("group remove failed gid="+to_string(gid)+" uid="+to_string(uid)+" err="+mutation.error);
                    const string publicError=(mutation.error=="群不存在" || mutation.error=="不能移除群主")
                        ? mutation.error : "移除失败";
                    k.sendBack(JsonHelper::createJson("success",false,"error",publicError),header);
                    return 1;
                }
                if(!mutation.changed)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","用户不在该群","key_epoch",mutation.epoch),header);
                    return 1;
                }

                notifyGroupMemberRemoved(gid,uid,"kicked",mutation.epoch);
                auditSecurityEvent(actor->id,"group_member_removed",actor->device_id,
                    JsonHelper::createJson("group_id",gid,"target_user_id",uid));
                k.sendBack(JsonHelper::createJson(
                    "success",true,"status","removed","group_id",gid,
                    "username",username,"key_epoch",mutation.epoch),header);
                return 1;
            },
            k,
            inf
        );
        return 0;
    });

    httpserver->setFunction("/api/groups/leave",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","POST, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type, x-filename",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS")
        {
            k.sendBack("",header);
            return 1;
        }
        if(inf.type!="POST") return -2;
        httpserver->putTask(
            [header](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                string authorization;
                HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
                const auto index=sessionIndexForBearer(authorization);
                const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
                if(!actor)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","token错误"),header);
                    return 1;
                }

                string gidText;
                JsonHelper::getValue(inf.body,gidText,"value","group_id");
                long gid=-1;
                NumberStringConvertUtil::toLong(gidText,gid);
                const auto group=groupInfoSnapshot(gid);
                if(gid<=0 || !group)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","群不存在"),header);
                    return 1;
                }
                if(group->owner_id==actor->id)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","群主不能直接退群，请先转让或解散群组"),header);
                    return 1;
                }

                const auto mutation=mutateGroupMemberAndEpoch(gid,actor->id,false);
                if(!mutation.ok)
                {
                    lf->writeLog("group leave failed gid="+to_string(gid)+" uid="+to_string(actor->id)+" err="+mutation.error);
                    const string publicError=(mutation.error=="群不存在" || mutation.error=="不能移除群主")
                        ? mutation.error : "退群失败";
                    k.sendBack(JsonHelper::createJson("success",false,"error",publicError),header);
                    return 1;
                }
                if(!mutation.changed)
                {
                    k.sendBack(JsonHelper::createJson("success",false,"error","你已不在该群","key_epoch",mutation.epoch),header);
                    return 1;
                }

                notifyGroupMemberRemoved(gid,actor->id,"left",mutation.epoch);
                k.sendBack(JsonHelper::createJson(
                    "success",true,"status","left","group_id",gid,
                    "key_epoch",mutation.epoch),header);
                return 1;
            },
            k,
            inf
        );
        return 0;
    });

    httpserver->setFunction("/api/groups/members",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            return -2;
        }
        if(inf.type!="GET") return -2;
        httpserver->putTask(
            [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                string token="",gidStr;
                HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                HttpStringUtil::get_value_str(inf.para,gidStr,"group_id");
                if(token.rfind("Bearer ",0)!=0 || token.length()<=7)
                {
                    string res; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误"),res);
                    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                    return 1;
                }
                token=token.substr(7);
                auto ti=g_state.indexForToken(token);
                if(!ti)
                {
                    string res; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误"),res);
                    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                    return 1;
                }
                long gid=-1;
                NumberStringConvertUtil::toLong(gidStr,gid);
                auto authSession=g_state.sessionSnapshot(*ti);
                if(!authSession || gid<=0 || !isGroupMember(gid,authSession->id))
                {
                    string res; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","无权限"),res);
                    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                    return 1;
                }
                SAConnection *con=getConn();
                if(con==nullptr)
                {
                    string res; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                    return 1;
                }
                try
                {
                    SACommand cmd(con,
                    "SELECT gm.role,gm.joined_at,gm.muted_until,u.username,u.display_name,u.avatar_url,u.pubkey_alg,u.pubkey_curve,u.pubkey_spki FROM t_group_member gm "
                    "JOIN t_user u ON gm.user_id=u.id "
                    "WHERE gm.group_id=:g ORDER BY CASE gm.role WHEN 'owner' THEN 0 WHEN 'admin' THEN 1 ELSE 2 END,gm.id ASC");
                    cmd.Param("g").setAsLong()=gid;
                    cmd.Execute();
                    string arr="[ ]";
                    while(cmd.FetchNext())
                    {
                        string role=cmd.Field("role").asString().GetMultiByteChars();
                        string joinedAt=cmd.Field("joined_at").asString().GetMultiByteChars();
                        long mutedUntil=cmd.Field("muted_until").asLong();
                        string uname=cmd.Field("username").asString().GetMultiByteChars();
                        string displayName=cmd.Field("display_name").asString().GetMultiByteChars();
                        if(displayName.empty()) displayName=uname;
                        string avatar=cmd.Field("avatar_url").asString().GetMultiByteChars();
                        string pkAlg=cmd.Field("pubkey_alg").asString().GetMultiByteChars();
                        string pkCurve=cmd.Field("pubkey_curve").asString().GetMultiByteChars();
                        string pkSpki=cmd.Field("pubkey_spki").asString().GetMultiByteChars();
                        arr=JsonHelper::jsonAdd(arr,JsonHelper::createArray(JsonHelper::toJsonArray(
                            JsonHelper::createJson(
                                "username",uname,
                                "display_name",displayName,
                                "role",role,
                                "is_owner",role=="owner",
                                "joined_at",joinedAt,
                                "muted_until",mutedUntil,
                                "avatar_url",avatar,
                                "public_key",JsonHelper::toJsonArray(JsonHelper::createJson("alg",pkAlg,"curve",pkCurve,"spki",pkSpki))
                            )
                        )));
                    }
                    backPool(con);
                    string res; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"members",JsonHelper::toJsonArray(arr)),res);
                    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                    return 1;
                }
                catch(...)
                {
                    disconnectDB(con);
                    string res; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                    return 1;
                }
            },
            k,
            inf
        );
        return 0;
    });

    httpserver->setFunction("/api/group_messages",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string cors=HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","GET, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type",
            "Access-Control-Max-Age","86400");
        if(inf.type=="OPTIONS")
        {
            k.sendBack("",cors);
            return 1;
        }
        if(inf.type!="GET") return -2;
        httpserver->putTask(
            [](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string authorization,groupText,beforeText,beforeIdText,limitText;
                HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
                HttpStringUtil::get_value_str(inf.para,groupText,"group_id");
                HttpStringUtil::get_value_str(inf.para,beforeText,"before");
                HttpStringUtil::get_value_str(inf.para,beforeIdText,"before_id");
                HttpStringUtil::get_value_str(inf.para,limitText,"limit");
                const auto sessionIndex=sessionIndexForBearer(authorization);
                const auto session=sessionIndex?g_state.sessionSnapshot(*sessionIndex):nullopt;
                long groupId=0,before=0,beforeId=0,limitRequested=0;
                NumberStringConvertUtil::toLong(groupText,groupId);
                NumberStringConvertUtil::toLong(beforeText,before);
                NumberStringConvertUtil::toLong(beforeIdText,beforeId);
                NumberStringConvertUtil::toLong(limitText,limitRequested);
                if(!session || groupId<=0 || !isGroupMember(groupId,session->id))
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(!session?"token错误或已过期":"无权限");
                    return 1;
                }
                inf.ctx["ok"]=false;
                inf.ctx["group_id"]=groupId;
                inf.ctx["before"]=before>0?before:static_cast<long>(sttveil::unixTimeMilliseconds()+1);
                inf.ctx["before_id"]=beforeId>0?beforeId:static_cast<long>(0x7fffffffffffffffL);
                inf.ctx["limit"]=static_cast<long>(sttveil::clampPageLimit(limitRequested,100,500));
                return 1;
            },k,inf);
        return 0;
    });

    httpserver->setFunction("/api/group_messages",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.ctx.count("error")) return 1;
        httpserver->putTask(
            [](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string dbErr;
                MYSQL *con=connectDBNative(dbErr);
                if(!con)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=dbErr.empty()?string("数据库连接失败"):dbErr;
                    return 1;
                }
                const long groupId=any_cast<long>(inf.ctx["group_id"]);
                const long before=any_cast<long>(inf.ctx["before"]);
                const long beforeId=any_cast<long>(inf.ctx["before_id"]);
                const long limit=any_cast<long>(inf.ctx["limit"]);
                const string orderExpression="COALESCE(NULLIF(server_ts,0),ts)";
                const string sql="SELECT id,payload_json,"+orderExpression+" AS order_ts "
                    "FROM t_group_message WHERE group_id="+to_string(groupId)+" AND ("+
                    orderExpression+"<"+to_string(before)+" OR ("+orderExpression+"="+to_string(before)+
                    " AND id<"+to_string(beforeId)+")) "
                    "ORDER BY order_ts DESC,id DESC LIMIT "+to_string(limit+1);
                if(mysql_query(con,sql.c_str())!=0)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(mysql_error(con));
                    mysql_close(con);
                    return 1;
                }
                MYSQL_RES *result=mysql_store_result(con);
                if(!result)
                {
                    inf.ctx["ok"]=false;
                    inf.ctx["error"]=string(mysql_error(con));
                    mysql_close(con);
                    return 1;
                }
                struct MessagePageRow { long id=0; long orderTs=0; string object; };
                vector<MessagePageRow> rows;
                MYSQL_ROW row;
                while((row=mysql_fetch_row(result))!=nullptr)
                {
                    unsigned long *lengths=mysql_fetch_lengths(result);
                    if(!row[1] || !lengths) continue;
                    string object=decodePayloadJsonStored(string(row[1],lengths[1]));
                    if(object.empty()) continue;
                    long rowId=0,orderTs=0;
                    if(row[0]) NumberStringConvertUtil::toLong(string(row[0],lengths[0]),rowId);
                    if(row[2]) NumberStringConvertUtil::toLong(string(row[2],lengths[2]),orderTs);
                    rows.push_back(MessagePageRow{rowId,orderTs,std::move(object)});
                }
                mysql_free_result(result);
                mysql_close(con);
                const bool hasMore=rows.size()>static_cast<size_t>(limit);
                if(hasMore) rows.resize(static_cast<size_t>(limit));
                reverse(rows.begin(),rows.end());
                string array="[";
                for(size_t i=0;i<rows.size();++i)
                {
                    if(i) array+=",";
                    array+=rows[i].object;
                }
                array+="]";
                const long nextBefore=rows.empty()?0:rows.front().orderTs;
                const long nextBeforeId=rows.empty()?0:rows.front().id;
                inf.ctx["ok"]=true;
                inf.ctx["body"]=JsonHelper::createJson("success",true,
                    "message",JsonHelper::toJsonArray(array),
                    "has_more",hasMore,"next_before",nextBefore,
                    "next_before_id",nextBeforeId,"limit",limit);
                return 1;
            },k,inf);
        return 0;
    });

    httpserver->setFunction("/api/group_messages",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        string body;
        if(inf.ctx.count("ok") && any_cast<bool>(inf.ctx["ok"])) body=any_cast<string>(inf.ctx["body"]);
        else body=JsonHelper::createJson("success",false,"error",inf.ctx.count("error")?any_cast<string>(inf.ctx["error"]):string("服务器错误"));
        string utf8;
        JsonHelper::jsonToUTF8(body,utf8);
        k.sendBack(utf8,HttpStringUtil::createHeader(
            "Content-Type","application/json; charset=utf-8",
            "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
            "Access-Control-Allow-Methods","GET, OPTIONS",
            "Access-Control-Allow-Headers","authorization, content-type",
            "Access-Control-Max-Age","86400"));
        return 1;
    });

    httpserver->setFunction("/api/friends",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="GET")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else if(inf.type=="DELETE")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    //解析json数据
                    string username;

                    JsonHelper::getValue(inf.body,username,"value","username");
                    
                    //存入
                    inf.ctx["username"]=move(username);

                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else
            return -2;
    });
    httpserver->setFunction("/api/friends",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "GET")
        {
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7)
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :查询朋友列表失败，token长度不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
                    inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :查询朋友列表失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        else if(inf.type=="DELETE")
        {
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :删除好友失败，token长度不合法或者没有请求体");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
                    inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
                    
                    if(any_cast<string>(inf.ctx["username"])=="")
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :删除好友失败，数据不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :删除好友失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "GET")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    //访问数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :查询朋友列表失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","改名失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                    SACommand cmd(con,
                    R"(
                        SELECT
                        u.id,
                        u.username,
                        COALESCE(NULLIF(u.display_name,''),u.username) AS display_name,
                        u.avatar_url,
                        u.pubkey_alg,
                        u.pubkey_curve,
                        u.pubkey_spki
                        FROM t_friend f
                        JOIN t_user u
                        ON u.id = IF(f.user_id = :uid, f.peer_id, f.user_id)
                        WHERE
                        (f.user_id = :uid OR f.peer_id = :uid)
                        AND f.status = 'accepted'
                    )");

                    cmd.Param("uid").setAsLong() = requestUser(inf).id;

                    cmd.Execute();
                    string dataArray="[ ]";
                    while(cmd.FetchNext())
                    {
                        uint64_t peer_id = cmd.Field("id").asLong();
                        std::string username = cmd.Field("username").asString().GetMultiByteChars();
                        std::string display_name = cmd.Field("display_name").asString().GetMultiByteChars();
                        std::string avatar = cmd.Field("avatar_url").asString().GetMultiByteChars();
                        std::string alg = cmd.Field("pubkey_alg").asString().GetMultiByteChars();
                        std::string curve = cmd.Field("pubkey_curve").asString().GetMultiByteChars();
                        std::string spki = cmd.Field("pubkey_spki").asString().GetMultiByteChars();
                        // 判断是否有未读消息。运行时缓存由多个 HTTP/WS 工作者共享，
                        // 因此必须在同一把状态锁下读取，避免容器并发读写和不一致快照。
                        bool unreaded=false;
                        long latest=0;
                        long read_ts=0;
                        bool have_read_ts=false;
                        bool have_latest=false;
                        const long current_user_id=requestUser(inf).id;
                        {
                            lock_guard<recursive_mutex> lock(g_state.mutex);
                            auto read_user=pop_test.find(current_user_id);
                            if(read_user!=pop_test.end())
                            {
                                auto read_peer=read_user->second.find(peer_id);
                                if(read_peer!=read_user->second.end())
                                {
                                    read_ts=read_peer->second;
                                    have_read_ts=true;
                                }
                            }

                            auto latest_sender=latest_test.find(peer_id);
                            if(latest_sender!=latest_test.end())
                            {
                                auto latest_recipient=latest_sender->second.find(current_user_id);
                                if(latest_recipient!=latest_sender->second.end())
                                {
                                    latest=latest_recipient->second;
                                    have_latest=true;
                                }
                            }
                        }
                        unreaded=have_latest && (!have_read_ts || latest>read_ts);
                       // cout<<ok<<endl;
                      // cout<<latest<<endl;
                       // cout<<read_ts<<endl;
                        //接入json
                        string jsonSingle=JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson("username",username,"display_name",display_name,"avatar_url",avatar,"has_unread",unreaded,"public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",alg,"crv",curve,"spki",spki)))));
                        dataArray=JsonHelper::jsonAdd(dataArray,jsonSingle);
                    }
                    
                    SACommand cmdd(con,
R"(
SELECT
    u.id,
    u.username,
    u.avatar_url
FROM t_friend f
JOIN t_user u
ON u.id = IF(f.user_id = :uid, f.peer_id, f.user_id)
WHERE
    (f.user_id = :uid OR f.peer_id = :uid)
AND
(
   (f.status='pending_out' AND f.peer_id=:uid)
OR (f.status='pending_in'  AND f.user_id=:uid)
)
)");

                    cmdd.Param("uid").setAsLong() = requestUser(inf).id;

                    cmdd.Execute();
                    string dataArrayR="[ ]";
                    while(cmdd.FetchNext())
                    {
                        std::string username = cmdd.Field("username").asString().GetMultiByteChars();
                        std::string avatar = cmdd.Field("avatar_url").asString().GetMultiByteChars();

                        // push 到 pending list
                        string jsonSingle=JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson("username",username,"display_name",username,"avatar_url",avatar,"direction","in")));
                        dataArrayR=JsonHelper::jsonAdd(dataArrayR,jsonSingle);
                    }
                   
                    lf->writeLog("username="+requestUser(inf).username+" :查询好友列表成功");
                    
                    backPool(con);
                    //发回json
                    
                    string res;
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"friends",JsonHelper::toJsonArray(dataArray),"requests",JsonHelper::toJsonArray(dataArrayR)),res);
                    inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :查询好友列表失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","查询好友列表失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :查询好友列表失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","查询好友列表失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else if(inf.type=="DELETE")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    lock_guard<mutex> friendMutationLock(g_friendMutationMutex);
                    inf.ctx["idA"]=-1;
                    inf.ctx["idB"]=-1;
                    inf.ctx["ws"]=false;
                    inf.ctx["ok"]=false;
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    if(requestUser(inf).username==any_cast<string>(inf.ctx["username"]))
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :删除好友失败，不能自己删自己");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","删除好友失败，自己删自己"),res);//肮脏
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    //数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :删除好友失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","删除好友失败，没能获取到数据库连接池的连接"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {

                        //检查用户是否存在 获取用户id
                        SACommand findUser(con,
                        "SELECT id FROM t_user WHERE username=:name");
                        string peer_username=any_cast<string>(inf.ctx["username"]);
                        findUser.Param("name").setAsString() = peer_username.c_str();
                        findUser.Execute();

                    if(!findUser.FetchNext())
                    {
                        // 用户不存在
                        lf->writeLog("username="+requestUser(inf).username+" :删除好友失败,用户不存在");
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","删除好友失败,用户不存在"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    long peer_id = findUser.Field(1).asLong();
                    

                    while (findUser.FetchNext()) {}

                    
                    //检查关系是否存在
                    SACommand check(con,
                    "SELECT status FROM t_friend WHERE user_id=:a AND peer_id=:b AND status=:c");
                    if(peer_id<requestUser(inf).id)
                    {
                        check.Param("a").setAsLong() = peer_id;
                        check.Param("b").setAsLong() = requestUser(inf).id;
                        check.Param("c").setAsString() = "accepted";
                    }
                    else
                    {
                        check.Param("b").setAsLong() = peer_id;
                        check.Param("a").setAsLong() = requestUser(inf).id;
                        check.Param("c").setAsString() = "accepted";
                    }
                    check.Execute();

                    if(!check.FetchNext())//不存在 失败
                    {
                        
                        lf->writeLog("username="+requestUser(inf).username+" :好友关系不存在 请注意不要做一些肮脏的事情");
                        backPool(con);
                        //发回json
                    
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","好友关系不存在，请注意不要做一些肮脏的事情"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    else//存在 删了
                    {
                        
                                while (check.FetchNext()) {}
                            // 数据库
                            SACommand upd(con,
                             "UPDATE t_friend SET status='none' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :删除好友成功");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            inf.ctx["idA"]=peer_id;
                            inf.ctx["idB"]=requestUser(inf).id;
                            inf.ctx["ws"]=true;
                            inf.ctx["ok"]=true;
                            inf.ctx["peer_id"]=peer_id;//inf.ctx["peer_msg"]=JsonHelper::createJson("type","friend_removed","username",peer_username);
                            return 1;
                            
                        
                        
                        
             
                    }
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :删除好友失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","删除好友失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :删除好友失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","删除好友失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "GET" || inf.type=="DELETE")
        {
            if(inf.type=="DELETE")
            {
            //修改内存
                if(any_cast<bool>(inf.ctx["ok"]))
                    deleteRelationship(any_cast<long>(inf.ctx["idA"]),any_cast<long>(inf.ctx["idB"]));
                
                //发websocket消息
                if(any_cast<bool>(inf.ctx["ws"]))
                    //wsserver->sendMessage(any_cast<long>(inf.ctx["peer_fd"]),any_cast<string>(inf.ctx["peer_msg"]));
                    sendToUser(any_cast<long>(inf.ctx["peer_id"]),"{ \"type\": \"friends_refresh\" }");
            }
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    httpserver->setFunction("/api/user",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
            {
                
                return 1;
            }
            else
            {
                
                return -2;
            }
        }
        else if(inf.type=="DELETE")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    // 解析一次性重认证证明。可重复使用的 password verifier 不再由客户端提交。
                    string proofObject,proofNonce,proofBase64,proofPurpose,proofVersionText;
                    JsonHelper::getValue(inf.body,proofObject,"value","reauthProof");
                    JsonHelper::getValue(proofObject,proofNonce,"value","nonce");
                    JsonHelper::getValue(proofObject,proofBase64,"value","proof");
                    JsonHelper::getValue(proofObject,proofPurpose,"value","purpose");
                    JsonHelper::getValue(proofObject,proofVersionText,"value","version");
                    long proofVersion=0;
                    NumberStringConvertUtil::toLong(proofVersionText,proofVersion);
                    inf.ctx["reauth_nonce"]=move(proofNonce);
                    inf.ctx["reauth_proof"]=move(proofBase64);
                    inf.ctx["reauth_purpose"]=move(proofPurpose);
                    inf.ctx["reauth_version"]=proofVersion;
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else
            return -2;
    });
    httpserver->setFunction("/api/user",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "DELETE")
        {
            const auto ii=sessionIndexForBearer(any_cast<string>(inf.ctx["token"]));
            const auto authSession=ii?g_state.sessionSnapshot(*ii):nullopt;
            if(!authSession)
                return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;
            if(inf.body.empty() || any_cast<long>(inf.ctx["reauth_version"])!=1 ||
               any_cast<string>(inf.ctx["reauth_purpose"])!="delete_account" ||
               !sttveil::isBase64DecodedSize(any_cast<string>(inf.ctx["reauth_proof"]),32))
                return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_reauth_proof"),securityHeaders(),"400")?1:-2;
            const auto challenge=consumeReauthChallenge(*authSession,"delete_account",
                any_cast<string>(inf.ctx["reauth_nonce"]),any_cast<string>(inf.ctx["reauth_proof"]));
            if(!challenge)
            {
                auditSecurityEvent(authSession->id,"reauth_failed",authSession->device_id,
                    JsonHelper::createJson("purpose","delete_account"));
                return k.sendBack(JsonHelper::createJson("success",false,"error","reauth_failed"),securityHeaders(),"403")?1:-2;
            }
            inf.ctx["password_kdf"]=challenge->password_kdf;
            inf.ctx["password_iterations_num"]=challenge->password_iterations;
            inf.ctx["password_salt"]=challenge->password_salt;
            inf.ctx["password_hash"]=challenge->verifier_base64;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/user",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "DELETE")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    inf.ctx["ok"]=false;
                    inf.ctx["username"]=" ";
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    
                    //访问数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :注销失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","注销失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                        //检查密码是否正确
                    SACommand cmd(con,
                        "SELECT username "
                        "FROM t_user "
                        "WHERE id = :id AND password_kdf=:password_kdf AND password_iterations=:password_iterations AND password_salt=:password_salt AND password_hash=:password_hash"
                    );
                    
                    cmd.Param("id").setAsLong() = requestUser(inf).id;
                    cmd.Param("password_kdf").setAsString() = (any_cast<string>(inf.ctx["password_kdf"])).c_str();
                    cmd.Param("password_iterations").setAsLong() = any_cast<long>(inf.ctx["password_iterations_num"]);
                    cmd.Param("password_salt").setAsString() = (any_cast<string>(inf.ctx["password_salt"])).c_str();
                    cmd.Param("password_hash").setAsString() = (any_cast<string>(inf.ctx["password_hash"])).c_str();
                    
                    cmd.Execute();
                    if(!cmd.FetchNext())
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :注销失败,密码错误");
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","注销失败，密码错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    while (cmd.FetchNext()) {}

                    
                    lf->writeLog("username="+requestUser(inf).username+" :密码验证成功");
                    
                    // 注销必须是一个事务：先删关联数据，最后删除用户本身。
                    // 这样任何一步失败都不会留下“用户没了、关系/群/消息还在”的半状态。
                    const long deletingUserId=requestUser(inf).id;
                    // 注销同样属于群成员生命周期：普通成员离开必须推进 key_epoch；
                    // 群主注销会解散其拥有的群，并通知其他在线成员。
                    vector<pair<long,long>> departedGroupEpochs; // group_id, new_epoch
                    vector<pair<long,vector<long>>> deletedGroupNotices; // group_id, remaining members
                    SACommand beginTx(con,"START TRANSACTION");
                    beginTx.Execute();
                    bool transactionOpen=true;
                    try
                    {
                        // 先锁定账号行；邀请新增成员也会先锁同一行，从而保证注销期间
                        // 不会出现新的群成员关系。
                        SACommand deletingUserLock(con,
                            "SELECT id FROM t_user WHERE id=:id AND password_kdf=:kdf "
                            "AND password_iterations=:iterations AND password_salt=:salt "
                            "AND password_hash=:hash FOR UPDATE");
                        deletingUserLock.Param("id").setAsLong()=deletingUserId;
                        deletingUserLock.Param("kdf").setAsString()=(any_cast<string>(inf.ctx["password_kdf"])).c_str();
                        deletingUserLock.Param("iterations").setAsLong()=any_cast<long>(inf.ctx["password_iterations_num"]);
                        deletingUserLock.Param("salt").setAsString()=(any_cast<string>(inf.ctx["password_salt"])).c_str();
                        deletingUserLock.Param("hash").setAsString()=(any_cast<string>(inf.ctx["password_hash"])).c_str();
                        deletingUserLock.Execute();
                        if(!deletingUserLock.FetchNext())
                        {
                            SACommand rollbackTx(con,"ROLLBACK");
                            rollbackTx.Execute();
                            transactionOpen=false;
                            backPool(con);
                            inf.ctx["body"]=JsonHelper::createJson("success",false,"error","密码已变化，请重新登录后再注销");
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                        }

                        vector<long> joinedGroupIds;
                        {
                            SACommand memberships(con,
                                "SELECT group_id FROM t_group_member WHERE user_id=:id ORDER BY group_id");
                            memberships.Param("id").setAsLong()=deletingUserId;
                            memberships.Execute();
                            while(memberships.FetchNext())
                                joinedGroupIds.push_back(memberships.Field("group_id").asLong());
                        }

                        // 与群消息、邀请、踢人使用相同的锁顺序：先群行，再成员行。
                        for(long groupId:joinedGroupIds)
                        {
                            SACommand groupLock(con,
                                "SELECT owner_id,key_epoch FROM t_group WHERE id=:g FOR UPDATE");
                            groupLock.Param("g").setAsLong()=groupId;
                            groupLock.Execute();
                            if(!groupLock.FetchNext()) continue;
                            const long ownerId=groupLock.Field("owner_id").asLong();

                            SACommand memberLock(con,
                                "SELECT role FROM t_group_member WHERE group_id=:g AND user_id=:u FOR UPDATE");
                            memberLock.Param("g").setAsLong()=groupId;
                            memberLock.Param("u").setAsLong()=deletingUserId;
                            memberLock.Execute();
                            if(!memberLock.FetchNext()) continue;

                            if(ownerId==deletingUserId)
                            {
                                vector<long> remainingMembers;
                                SACommand members(con,
                                    "SELECT user_id FROM t_group_member WHERE group_id=:g AND user_id<>:u");
                                members.Param("g").setAsLong()=groupId;
                                members.Param("u").setAsLong()=deletingUserId;
                                members.Execute();
                                while(members.FetchNext())
                                    remainingMembers.push_back(members.Field("user_id").asLong());
                                deletedGroupNotices.emplace_back(groupId,move(remainingMembers));
                            }
                            else
                            {
                                SACommand removeMembership(con,
                                    "DELETE FROM t_group_member WHERE group_id=:g AND user_id=:u AND role<>'owner'");
                                removeMembership.Param("g").setAsLong()=groupId;
                                removeMembership.Param("u").setAsLong()=deletingUserId;
                                removeMembership.Execute();
                                if(removeMembership.RowsAffected()!=1)
                                    throw SAException(0,"account group membership delete affected unexpected rows");

                                SACommand bumpEpoch(con,
                                    "UPDATE t_group SET key_epoch=key_epoch+1 WHERE id=:g");
                                bumpEpoch.Param("g").setAsLong()=groupId;
                                bumpEpoch.Execute();
                                if(bumpEpoch.RowsAffected()!=1)
                                    throw SAException(0,"account group epoch update affected unexpected rows");

                                SACommand readEpoch(con,"SELECT key_epoch FROM t_group WHERE id=:g");
                                readEpoch.Param("g").setAsLong()=groupId;
                                readEpoch.Execute();
                                if(!readEpoch.FetchNext())
                                    throw SAException(0,"account group epoch read failed");
                                departedGroupEpochs.emplace_back(
                                    groupId,max<long>(1,readEpoch.Field("key_epoch").asLong()));
                            }
                        }

                        auto execUserScoped=[&](const string &sql)
                        {
                            SACommand command(con,sql);
                            command.Param("id").setAsLong()=deletingUserId;
                            command.Execute();
                        };

                        execUserScoped(
                            "DELETE c FROM t_file_upload_chunk c "
                            "INNER JOIN t_file_upload u ON u.upload_id=c.upload_id "
                            "WHERE u.user_id=:id");
                        execUserScoped("DELETE FROM t_file_upload WHERE user_id=:id");
                        execUserScoped(
                            "DELETE FROM t_file_grant WHERE (scope_type='group' AND scope_id IN "
                            "(SELECT id FROM t_group WHERE owner_id=:id)) OR "
                            "(scope_type='user' AND scope_id=:id) OR created_by=:id");
                        execUserScoped(
                            "DELETE FROM t_group_message WHERE group_id IN "
                            "(SELECT id FROM t_group WHERE owner_id=:id)");
                        execUserScoped(
                            "DELETE FROM t_group_invitation WHERE group_id IN "
                            "(SELECT id FROM t_group WHERE owner_id=:id)");
                        execUserScoped(
                            "DELETE FROM t_group_member WHERE group_id IN "
                            "(SELECT id FROM t_group WHERE owner_id=:id)");
                        execUserScoped("DELETE FROM t_group WHERE owner_id=:id");
                        execUserScoped("DELETE FROM t_group_member WHERE user_id=:id");
                        execUserScoped("DELETE FROM t_group_message WHERE from_id=:id");
                        execUserScoped("DELETE FROM t_message WHERE from_id=:id OR to_id=:id");
                        execUserScoped("DELETE FROM t_read_receipt WHERE user_id=:id OR peer_id=:id");
                        execUserScoped("DELETE FROM t_group_invitation WHERE inviter_id=:id OR invitee_id=:id");
                        execUserScoped("DELETE FROM t_friend WHERE user_id=:id OR peer_id=:id");
                        execUserScoped("DELETE FROM t_device WHERE user_id=:id");
                        execUserScoped("DELETE FROM t_security_event WHERE user_id=:id");

                        SACommand deleteUserRow(con,"DELETE FROM t_user WHERE id=:id");
                        deleteUserRow.Param("id").setAsLong()=deletingUserId;
                        deleteUserRow.Execute();
                        if(deleteUserRow.RowsAffected()!=1)
                            throw SAException(0,"user row was not deleted");

                        SACommand commitTx(con,"COMMIT");
                        commitTx.Execute();
                        transactionOpen=false;
                    }
                    catch(...)
                    {
                        if(transactionOpen)
                        {
                            try
                            {
                                SACommand rollbackTx(con,"ROLLBACK");
                                rollbackTx.Execute();
                            }
                            catch(...) {}
                        }
                        throw;
                    }

                    // 数据库提交后再更新内存并通知，避免向客户端发布最终回滚的状态。
                    for(const auto &[groupId,newEpoch]:departedGroupEpochs)
                    {
                        {
                            lock_guard<recursive_mutex> lock(g_state.mutex);
                            auto group=idToGroup.find(groupId);
                            if(group!=idToGroup.end()) group->second.key_epoch=newEpoch;
                        }
                        removeGroupMemberMem(groupId,deletingUserId);
                        notifyGroupEpochChanged(groupId);
                    }
                    for(const auto &[groupId,members]:deletedGroupNotices)
                        notifyGroupDeleted(groupId,members,"owner_account_deleted");

                    // 清理未完成上传及已完成文件的所有权元数据。
                    if(g_uploadStore) g_uploadStore->cleanupOwner(deletingUserId);

                    //踢人下线
                    lf->writeLog("username="+requestUser(inf).username+" :注销成功");


                    backPool(con);
                    //发回json
                    
                    string res;
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true),res);
                    inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        inf.ctx["username"]=requestUser(inf).username;
                        inf.ctx["deleted_user_id"]=deletingUserId;
                        inf.ctx["ok"]=true;
                        return 1;
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :注销失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","注销失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :注销失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","注销失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","DELETE, PATCH, GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/user",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "DELETE")
        {
            const bool ok=inf.ctx.count("ok") && any_cast<bool>(inf.ctx["ok"]);
            const long deletedUserId=(ok && inf.ctx.count("deleted_user_id"))
                ? any_cast<long>(inf.ctx["deleted_user_id"]):-1;
            if(ok) deleteUser(any_cast<string>(inf.ctx["username"]));
            const bool shouldClose=any_cast<bool>(inf.ctx["close"]);
            const bool sent=k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
            if(deletedUserId>0) revokeAndCloseUserSessions(deletedUserId,"account_deleted");
            return (!sent || shouldClose)?-2:1;
        }
        return 1;
    });
    httpserver->setFunction("/api/user/password",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            return k.sendBack("",HttpStringUtil::createHeader(
                "Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),
                "Access-Control-Allow-Methods","GET, POST, OPTIONS",
                "Access-Control-Allow-Headers","authorization, content-type, x-filename",
                "Access-Control-Max-Age","86400")) ? 1 : -2;
        }
        if(inf.type!="POST") return -2;

        httpserver->putTask(
            [](HttpServerFDHandler&, HttpRequestInformation& inf) -> int {
                string token;
                HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                inf.ctx["token"]=move(token);

                string proofObject,proofNonce,proofBase64,proofPurpose,proofVersionText;
                JsonHelper::getValue(inf.body,proofObject,"value","reauthProof");
                JsonHelper::getValue(proofObject,proofNonce,"value","nonce");
                JsonHelper::getValue(proofObject,proofBase64,"value","proof");
                JsonHelper::getValue(proofObject,proofPurpose,"value","purpose");
                JsonHelper::getValue(proofObject,proofVersionText,"value","version");
                long proofVersion=0;
                NumberStringConvertUtil::toLong(proofVersionText,proofVersion);
                inf.ctx["reauth_nonce"]=move(proofNonce);
                inf.ctx["reauth_proof"]=move(proofBase64);
                inf.ctx["reauth_purpose"]=move(proofPurpose);
                inf.ctx["reauth_version"]=proofVersion;

                string passwordNew,privatekey;
                string passwordKdfNew,passwordIterationsNew,passwordSaltNew,passwordHashNew;
                string prikeyKdf,prikeyIterations,prikeySalt,prikeyCipher,prikeyIv,prikeyCiphertext;
                long passwordIterationsNumNew=0,prikeyIterationsNum=0;

                JsonHelper::getValue(inf.body,passwordNew,"value","newPasswordHash");
                JsonHelper::getValue(passwordNew,passwordKdfNew,"value","kdf");
                JsonHelper::getValue(passwordNew,passwordIterationsNew,"value","iterations");
                JsonHelper::getValue(passwordNew,passwordSaltNew,"value","salt");
                JsonHelper::getValue(passwordNew,passwordHashNew,"value","hash");

                JsonHelper::getValue(inf.body,privatekey,"value","newEncryptedPrivateKey");
                JsonHelper::getValue(privatekey,prikeyKdf,"value","kdf");
                JsonHelper::getValue(privatekey,prikeyIterations,"value","iterations");
                JsonHelper::getValue(privatekey,prikeySalt,"value","salt");
                JsonHelper::getValue(privatekey,prikeyCipher,"value","cipher");
                JsonHelper::getValue(privatekey,prikeyIv,"value","iv");
                JsonHelper::getValue(privatekey,prikeyCiphertext,"value","ciphertext");

                NumberStringConvertUtil::toLong(passwordIterationsNew,passwordIterationsNumNew);
                NumberStringConvertUtil::toLong(prikeyIterations,prikeyIterationsNum);
                inf.ctx["password_kdf_new"]=move(passwordKdfNew);
                inf.ctx["password_iterations_num_new"]=passwordIterationsNumNew;
                inf.ctx["password_salt_new"]=move(passwordSaltNew);
                inf.ctx["password_hash_new"]=move(passwordHashNew);
                inf.ctx["prikey_kdf"]=move(prikeyKdf);
                inf.ctx["prikey_iterations_num"]=prikeyIterationsNum;
                inf.ctx["prikey_salt"]=move(prikeySalt);
                inf.ctx["prikey_cipher"]=move(prikeyCipher);
                inf.ctx["prikey_iv"]=move(prikeyIv);
                inf.ctx["prikey_ciphertext"]=move(prikeyCiphertext);
                return 1;
            }, k, inf);
        return 0;
    });
    httpserver->setFunction("/api/user/password",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type != "POST") return 1;
        const auto ii=sessionIndexForBearer(any_cast<string>(inf.ctx["token"]));
        const auto authSession=ii?g_state.sessionSnapshot(*ii):nullopt;
        if(!authSession)
            return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),securityHeaders(),"401")?1:-2;

        const bool validNewMaterial =
            any_cast<long>(inf.ctx["password_iterations_num_new"])>=200000 &&
            any_cast<long>(inf.ctx["password_iterations_num_new"])<=2000000 &&
            any_cast<long>(inf.ctx["prikey_iterations_num"])>=200000 &&
            any_cast<long>(inf.ctx["prikey_iterations_num"])<=2000000 &&
            any_cast<string>(inf.ctx["password_kdf_new"])=="PBKDF2-HMAC-SHA256" &&
            any_cast<string>(inf.ctx["prikey_kdf"])=="PBKDF2-HMAC-SHA256" &&
            any_cast<string>(inf.ctx["prikey_cipher"])=="AES-256-GCM" &&
            sttveil::isBase64DecodedSize(any_cast<string>(inf.ctx["password_salt_new"]),16) &&
            sttveil::isBase64DecodedSize(any_cast<string>(inf.ctx["password_hash_new"]),32) &&
            sttveil::isBase64DecodedSize(any_cast<string>(inf.ctx["prikey_salt"]),16) &&
            sttveil::isBase64DecodedSize(any_cast<string>(inf.ctx["prikey_iv"]),12) &&
            sttveil::isBase64DecodedSizeRange(any_cast<string>(inf.ctx["prikey_ciphertext"]),64,16384);
        if(inf.body.empty() || any_cast<long>(inf.ctx["reauth_version"])!=1 ||
           any_cast<string>(inf.ctx["reauth_purpose"])!="change_password" ||
           !sttveil::isBase64DecodedSize(any_cast<string>(inf.ctx["reauth_proof"]),32) || !validNewMaterial)
            return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_password_update"),securityHeaders(),"400")?1:-2;

        const auto challenge=consumeReauthChallenge(*authSession,"change_password",
            any_cast<string>(inf.ctx["reauth_nonce"]),any_cast<string>(inf.ctx["reauth_proof"]));
        if(!challenge)
        {
            auditSecurityEvent(authSession->id,"reauth_failed",authSession->device_id,
                JsonHelper::createJson("purpose","change_password"));
            return k.sendBack(JsonHelper::createJson("success",false,"error","reauth_failed"),securityHeaders(),"403")?1:-2;
        }
        inf.ctx["password_kdf_old"]=challenge->password_kdf;
        inf.ctx["password_iterations_num_old"]=challenge->password_iterations;
        inf.ctx["password_salt_old"]=challenge->password_salt;
        inf.ctx["password_hash_old"]=challenge->verifier_base64;
        inf.ctx["auth_session"]=*authSession;
        inf.ctx["userinf_fd"]=*ii;
        return 1;
    });
    httpserver->setFunction("/api/user/password",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    
                    //数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :改密码失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","改密码失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {

                        //检查原密码是否正确
                        SACommand cmd(con,
                        "SELECT username "
                        "FROM t_user "
                        "WHERE id = :id AND password_kdf=:password_kdf AND password_iterations=:password_iterations AND password_salt=:password_salt AND password_hash=:password_hash"
                    );
                    
                    cmd.Param("id").setAsLong() = requestUser(inf).id;
                    cmd.Param("password_kdf").setAsString() = (any_cast<string>(inf.ctx["password_kdf_old"])).c_str();
                    cmd.Param("password_iterations").setAsLong() = any_cast<long>(inf.ctx["password_iterations_num_old"]);
                    cmd.Param("password_salt").setAsString() = (any_cast<string>(inf.ctx["password_salt_old"])).c_str();
                    cmd.Param("password_hash").setAsString() = (any_cast<string>(inf.ctx["password_hash_old"])).c_str();
                    
                    cmd.Execute();
                    if(!cmd.FetchNext())
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :改密码失败,密码错误");
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","改密码失败，密码错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    while (cmd.FetchNext()) {}

                    
                    lf->writeLog("username="+requestUser(inf).username+" :密码验证成功");
                    //存入新数据
                    SACommand cmdd(con,
                        "UPDATE t_user "
                        "SET password_kdf = :password_kdf, password_iterations= :password_iterations_num_new, password_salt= :password_salt_new, password_hash= :password_hash_new, prikey_kdf= :prikey_kdf, prikey_iterations=:prikey_iterations_num, prikey_salt=:prikey_salt, prikey_cipher=:prikey_cipher, prikey_iv=:prikey_iv, prikey_ciphertext=:prikey_ciphertext "
                        "WHERE id = :id AND password_kdf=:password_kdf_old AND password_iterations=:password_iterations_old "
                        "AND password_salt=:password_salt_old AND password_hash=:password_hash_old"
                    );
                    
                    cmdd.Param("password_kdf").setAsString() =(any_cast<string>(inf.ctx["password_kdf_new"])).c_str();
                    cmdd.Param("password_iterations_num_new").setAsLong() =(any_cast<long>(inf.ctx["password_iterations_num_new"]));
                    cmdd.Param("password_salt_new").setAsString() =(any_cast<string>(inf.ctx["password_salt_new"])).c_str();
                    cmdd.Param("password_hash_new").setAsString() =(any_cast<string>(inf.ctx["password_hash_new"])).c_str();
                    cmdd.Param("prikey_kdf").setAsString() =(any_cast<string>(inf.ctx["prikey_kdf"])).c_str();
                    cmdd.Param("prikey_iterations_num").setAsLong() =(any_cast<long>(inf.ctx["prikey_iterations_num"]));
                    cmdd.Param("prikey_salt").setAsString() =(any_cast<string>(inf.ctx["prikey_salt"])).c_str();
                    cmdd.Param("prikey_cipher").setAsString() =(any_cast<string>(inf.ctx["prikey_cipher"])).c_str();
                    cmdd.Param("prikey_iv").setAsString() =(any_cast<string>(inf.ctx["prikey_iv"])).c_str();
                    cmdd.Param("prikey_ciphertext").setAsString() =(any_cast<string>(inf.ctx["prikey_ciphertext"])).c_str();
                    cmdd.Param("id").setAsLong()=requestUser(inf).id;
                    cmdd.Param("password_kdf_old").setAsString()=(any_cast<string>(inf.ctx["password_kdf_old"])).c_str();
                    cmdd.Param("password_iterations_old").setAsLong()=any_cast<long>(inf.ctx["password_iterations_num_old"]);
                    cmdd.Param("password_salt_old").setAsString()=(any_cast<string>(inf.ctx["password_salt_old"])).c_str();
                    cmdd.Param("password_hash_old").setAsString()=(any_cast<string>(inf.ctx["password_hash_old"])).c_str();
                    cmdd.Execute();
                    if(cmdd.RowsAffected()!=1)
                    {
                        backPool(con);
                        inf.ctx["body"]=JsonHelper::createJson("success",false,"error","密码已被其他会话修改，请重新登录");
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    
                    lf->writeLog("username="+requestUser(inf).username+" :改密码成功");
                    backPool(con);
                    //发回json
                    
                    string res;
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"requires_relogin",true),res);
                    inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        inf.ctx["password_changed_user_id"]=requestUser(inf).id;
                        return 1;
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :改密码失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","改密码失败失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :改密码失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","改密码失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/user/password",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            const bool shouldClose=any_cast<bool>(inf.ctx["close"]);
            const bool sent=k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
            auto changed=inf.ctx.find("password_changed_user_id");
            if(changed!=inf.ctx.end())
            {
                try { revokeAndCloseUserSessions(any_cast<long>(changed->second),"password_changed"); }
                catch(const bad_any_cast &) {}
            }
            return (!sent || shouldClose)?-2:1;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/request",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    //解析json数据
                    string username;

                    JsonHelper::getValue(inf.body,username,"value","username");
                    
                    //存入
                    inf.ctx["username"]=move(username);

                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else 
            return -2;
    });
    httpserver->setFunction("/api/friends/request",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {   
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :发送好友请求失败，token长度不合法或者没有请求体");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
                    inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
                    
                    if(any_cast<string>(inf.ctx["username"])=="")
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :发送好友请求失败失败，数据不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :发送好友请求失败失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/request",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    lock_guard<mutex> friendMutationLock(g_friendMutationMutex);
                    inf.ctx["ok"]=false;
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    if(requestUser(inf).username==any_cast<string>(inf.ctx["username"]))
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，自己加自己");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","发送好友请求失败，自己加自己"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    //数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","发送好友请求失败，没能获取到数据库连接池的连接"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {

                        //检查用户是否存在 获取用户id
                        SACommand findUser(con,
                        "SELECT id,pubkey_alg,pubkey_curve,pubkey_spki FROM t_user WHERE username=:name");
                        string peer_username=any_cast<string>(inf.ctx["username"]);
                        findUser.Param("name").setAsString() = peer_username.c_str();
                        findUser.Execute();

                    if(!findUser.FetchNext())
                    {
                        // 用户不存在
                        lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败,用户不存在");
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","发送好友请求失败,用户不存在"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    long peer_id = findUser.Field(1).asLong();
                    string pubkey_alg=findUser.Field("pubkey_alg").asString().GetMultiByteChars();
                    string pubkey_curve=findUser.Field("pubkey_curve").asString().GetMultiByteChars();
                    string pubkey_spki=findUser.Field("pubkey_spki").asString().GetMultiByteChars();
                    while (findUser.FetchNext()) {}

                    //申请信息存入好友表
                    //检查是否存在
                    SACommand check(con,
                    "SELECT status FROM t_friend WHERE user_id=:a AND peer_id=:b");
                    if(peer_id<requestUser(inf).id)
                    {
                        check.Param("a").setAsLong() = peer_id;
                        check.Param("b").setAsLong() = requestUser(inf).id;
                    }
                    else
                    {
                        check.Param("b").setAsLong() = peer_id;
                        check.Param("a").setAsLong() = requestUser(inf).id;
                    }
                    check.Execute();

                    if(!check.FetchNext())//不存在 插入
                    {
                        while (check.FetchNext()) {}
                        string status;
                        
                        SACommand ins(con,
                        "INSERT INTO t_friend(user_id,peer_id,status) VALUES(:a,:b,:s)");

                        if(peer_id<requestUser(inf).id)
                        {
                            ins.Param("a").setAsLong() = peer_id;
                            ins.Param("b").setAsLong() = requestUser(inf).id;
                            status="pending_in";
                            ins.Param("s").setAsString() = status.c_str();
                        }
                        else
                        {
                            ins.Param("b").setAsLong() = peer_id;
                            ins.Param("a").setAsLong() = requestUser(inf).id;
                            status="pending_out";
                            ins.Param("s").setAsString() = status.c_str();
                        }

                        ins.Execute();
                        lf->writeLog("username="+requestUser(inf).username+" :发送好友请求成功");
                    
                        backPool(con);
                        //发回json
                    
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status","pending"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=true;
                            inf.ctx["peer_id"]=peer_id;
                        return 1;
                    }
                    else//存在 分情况
                    {
                        string old = check.Field("status").asString().GetMultiByteChars();
                        if(old == "accepted")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，已经是朋友了");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","已经是朋友了"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        if(old == "none")
                        {
                            string status;
                            while (check.FetchNext()) {}
                            // 对方之前加你 —— 直接接受
                            SACommand upd(con,
                             "UPDATE t_friend SET status=:s WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                                status="pending_in";
                                upd.Param("s").setAsString() = status.c_str();
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                                status="pending_out";
                                upd.Param("s").setAsString() = status.c_str();
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求成功");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status","pending"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            inf.ctx["ok"]=true;
                            inf.ctx["peer_id"]=peer_id;
                            return 1;
                        }
                        if(old == "blocked")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，黑名单状态");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","黑名单状态"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        if(old == "pending_out")
                        {
                            if(requestUser(inf).id<peer_id)
                            {
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，已经发送过了");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","已经发送过了"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                            else// 对方之前加你 直接接受
                            {
                                while (check.FetchNext()) {}
                            // 对方之前加你 —— 直接接受
                            SACommand upd(con,
                             "UPDATE t_friend SET status='accepted' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求成功，对方早就添加你了 直接成为好友");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status","accepted","public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",pubkey_alg,"crv",pubkey_curve,"spki",pubkey_spki))),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            inf.ctx["ok"]=true;
                            inf.ctx["peer_id"]=peer_id;
                            //inf.ctx["peer_msg"]=JsonHelper::createJson("type","friend_accepted","username",requestUser(inf).username,"display_name",requestUser(inf).username,"avatar_url",requestUser(inf).avatar_url,"public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",requestUser(inf).kty,"crv",requestUser(inf).crv,"spki",requestUser(inf).spki)));
                            return 1;
                            }
                        }
                        if(old == "pending_in")
                        {
                            if(requestUser(inf).id<peer_id)
                            {
                            while (check.FetchNext()) {}
                            // 对方之前加你 —— 直接接受
                            SACommand upd(con,
                             "UPDATE t_friend SET status='accepted' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求成功，对方早就添加你了 直接成为好友");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status","accepted","public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",pubkey_alg,"crv",pubkey_curve,"spki",pubkey_spki))),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            inf.ctx["ok"]=true;
                            inf.ctx["peer_id"]=peer_id;
                            //inf.ctx["peer_msg"]=JsonHelper::createJson("type","friend_accepted","username",requestUser(inf).username,"display_name",requestUser(inf).username,"avatar_url",requestUser(inf).avatar_url,"public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",requestUser(inf).kty,"crv",requestUser(inf).crv,"spki",requestUser(inf).spki)));
                            return 1;
                            }
                            else
                            {
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，已经发送过了");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","已经发送过了"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                        }
             
                    }
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","发送好友请求失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :发送好友请求失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","发送好友请求失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/request",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            if(any_cast<bool>(inf.ctx["ok"]))
            {
               // wsserver->sendMessage(any_cast<long>(inf.ctx["peer_fd"]),any_cast<string>(inf.ctx["peer_msg"]));
               sendToUser(any_cast<long>(inf.ctx["peer_id"]),"{ \"type\": \"friends_refresh\" }");
            }
            
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/accept",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    //解析json数据
                    string username;

                    JsonHelper::getValue(inf.body,username,"value","username");
                    
                    //存入
                    inf.ctx["username"]=move(username);

                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else 
            return -2;
    });
    httpserver->setFunction("/api/friends/accept",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {   
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :同意好友请求失败，token长度不合法或者没有请求体");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
                    inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
                    
                    if(any_cast<string>(inf.ctx["username"])=="")
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :同意好友请求失败失败，数据不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :同意好友请求失败失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/accept",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    lock_guard<mutex> friendMutationLock(g_friendMutationMutex);
                    inf.ctx["idA"]=-1;
                    inf.ctx["idB"]=-1;
                    inf.ctx["ws"]=false;
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    if(requestUser(inf).username==any_cast<string>(inf.ctx["username"]))
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败，不能自己加自己");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败，自己加自己"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    //数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败，没能获取到数据库连接池的连接"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {

                        //检查用户是否存在 获取用户id
                        SACommand findUser(con,
                        "SELECT id,pubkey_alg,pubkey_curve,pubkey_spki FROM t_user WHERE username=:name");
                        string peer_username=any_cast<string>(inf.ctx["username"]);
                        findUser.Param("name").setAsString() = peer_username.c_str();
                        findUser.Execute();

                    if(!findUser.FetchNext())
                    {
                        // 用户不存在
                        lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败,用户不存在");
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败,用户不存在"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    long peer_id = findUser.Field(1).asLong();
                    string pubkey_alg=findUser.Field("pubkey_alg").asString().GetMultiByteChars();
                    string pubkey_curve=findUser.Field("pubkey_curve").asString().GetMultiByteChars();
                    string pubkey_spki=findUser.Field("pubkey_spki").asString().GetMultiByteChars();

                    while (findUser.FetchNext()) {}


                    //通过信息存入好友表
                    //检查申请是否存在
                    SACommand check(con,
                    "SELECT status FROM t_friend WHERE user_id=:a AND peer_id=:b");
                    if(peer_id<requestUser(inf).id)
                    {
                        check.Param("a").setAsLong() = peer_id;
                        check.Param("b").setAsLong() = requestUser(inf).id;
                    }
                    else
                    {
                        check.Param("b").setAsLong() = peer_id;
                        check.Param("a").setAsLong() = requestUser(inf).id;
                    }
                    check.Execute();

                    if(!check.FetchNext())//不存在 失败
                    {
                        
                    
                        backPool(con);
                        //发回json
                    
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败,对方根本没加你1，请注意不要做一些肮脏的事情"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    else//存在 分情况
                    {
                        string old = check.Field("status").asString().GetMultiByteChars();
                        if(old == "accepted")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败，已经是朋友了 请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败，已经是朋友了 请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        if(old == "none")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败,对方根本没加你21，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败,对方根本没加你，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                        }
                        if(old == "blocked")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败，黑名单状态，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败，黑名单状态，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        if(old == "pending_out")
                        {
                            if(requestUser(inf).id<peer_id)
                            {
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败,对方根本没加你21，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败,对方根本没加你，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                            else
                            {
                                while (check.FetchNext()) {}
                            // 对方之前加你 —— 直接接受
                            SACommand upd(con,
                             "UPDATE t_friend SET status='accepted' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求成功");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status","accepted","public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",pubkey_alg,"crv",pubkey_curve,"spki",pubkey_spki))),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            inf.ctx["idA"]=peer_id;
                            inf.ctx["idB"]=requestUser(inf).id;
                            inf.ctx["ws"]=true;
                            inf.ctx["peer_id"]=peer_id;
                            //inf.ctx["peer_msg"]=JsonHelper::createJson("type","friend_accepted","username",requestUser(inf).username,"display_name",requestUser(inf).username,"avatar_url",requestUser(inf).avatar_url,"public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",requestUser(inf).kty,"crv",requestUser(inf).crv,"spki",requestUser(inf).spki)));
                            return 1;
                            }
                        }
                        if(old == "pending_in")
                        {
                            if(requestUser(inf).id<peer_id)
                            {
                            while (check.FetchNext()) {}
                            // 对方之前加你 —— 直接接受
                            SACommand upd(con,
                             "UPDATE t_friend SET status='accepted' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求成功");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"status","accepted","public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",pubkey_alg,"crv",pubkey_curve,"spki",pubkey_spki))),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            inf.ctx["idA"]=peer_id;
                            inf.ctx["idB"]=requestUser(inf).id;
                            inf.ctx["ws"]=true;
                            inf.ctx["peer_id"]=peer_id;
                            //inf.ctx["peer_msg"]=JsonHelper::createJson("type","friend_accepted","username",requestUser(inf).username,"display_name",requestUser(inf).username,"avatar_url",requestUser(inf).avatar_url,"public_key",JsonHelper::toJsonArray(JsonHelper::createJson("kty",requestUser(inf).kty,"crv",requestUser(inf).crv,"spki",requestUser(inf).spki)));
                            return 1;
                            }
                            else
                            {
                                lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败,对方根本没加你22，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败,对方根本没加你，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                        }
             
                    }
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :通过好友请求失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","通过好友请求失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/accept",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            //ws转发
            if(any_cast<bool>(inf.ctx["ws"]))
            {
                //wsserver->sendMessage(any_cast<long>(inf.ctx["peer_fd"]),any_cast<string>(inf.ctx["peer_msg"]));
                sendToUser(any_cast<long>(inf.ctx["peer_id"]),"{ \"type\": \"friends_refresh\" }");
            }
            //更新内存
            addRelationship(any_cast<long>(inf.ctx["idA"]),any_cast<long>(inf.ctx["idB"]));
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/reject",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type=="POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    //解析token
                    string token="";
                    HttpStringUtil::get_value_header(inf.header,token,"Authorization");
                    
                    inf.ctx["token"]=move(token);
                    //解析json数据
                    string username;

                    JsonHelper::getValue(inf.body,username,"value","username");
                    
                    //存入
                    inf.ctx["username"]=move(username);

                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        else 
            return -2;
    });
    httpserver->setFunction("/api/friends/reject",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {   
            if(any_cast<string>(inf.ctx["token"]).rfind("Bearer ",0)!=0||any_cast<string>(inf.ctx["token"]).length()<=7||inf.body.length()==0)
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :拒绝好友请求失败，token长度不合法或者没有请求体");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
                    inf.ctx["token"]=any_cast<string>(inf.ctx["token"]).substr(7); 
                    
                    if(any_cast<string>(inf.ctx["username"])=="")
                    {
                        lf->writeLog("fd="+to_string(inf.fd)+" :拒绝好友请求失败失败，数据不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                        return -2;
                    }
            //检验token
            auto ii=g_state.indexForToken(any_cast<string>(inf.ctx["token"]));
            if(!ii)//找不到token
            {
                lf->writeLog("fd="+to_string(inf.fd)+" :拒绝好友请求失败失败，token错误");
                string res;
                JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","token错误，请勿做一些肮脏的事情。"),res);
                k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400"));
                //严重错误 必须关掉连接 说明他绕过了前端
                return -2;
            }
            auto authSession=g_state.sessionSnapshot(*ii);
            if(!authSession) return -2;
            inf.ctx["auth_session"]=*authSession;
            inf.ctx["userinf_fd"]=*ii;
            return 1;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/reject",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    lock_guard<mutex> friendMutationLock(g_friendMutationMutex);
                    //导出在userinf中的下标
                    long userinf_fd=any_cast<long>(inf.ctx["userinf_fd"]);
                    if(requestUser(inf).username==any_cast<string>(inf.ctx["username"]))
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败，不能自己拒绝自己");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败，自己拒绝自己"),res);//肮脏
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    //数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败，没能获取到数据库连接池的连接"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {

                        //检查用户是否存在 获取用户id
                        SACommand findUser(con,
                        "SELECT id FROM t_user WHERE username=:name");
                        string peer_username=any_cast<string>(inf.ctx["username"]);
                        findUser.Param("name").setAsString() = peer_username.c_str();
                        findUser.Execute();

                    if(!findUser.FetchNext())
                    {
                        // 用户不存在
                        lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败,用户不存在");
                        backPool(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败,用户不存在"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }

                    long peer_id = findUser.Field(1).asLong();
                    

                    while (findUser.FetchNext()) {}

                    //通过信息存入好友表
                    //检查申请是否存在
                    SACommand check(con,
                    "SELECT status FROM t_friend WHERE user_id=:a AND peer_id=:b");
                    if(peer_id<requestUser(inf).id)
                    {
                        check.Param("a").setAsLong() = peer_id;
                        check.Param("b").setAsLong() = requestUser(inf).id;
                    }
                    else
                    {
                        check.Param("b").setAsLong() = peer_id;
                        check.Param("a").setAsLong() = requestUser(inf).id;
                    }
                    check.Execute();

                    if(!check.FetchNext())//不存在 失败
                    {
                        
                    
                        backPool(con);
                        //发回json
                    
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败,对方根本没加你1，请注意不要做一些肮脏的事情"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    else//存在 分情况
                    {
                        string old = check.Field("status").asString().GetMultiByteChars();
                        if(old == "accepted")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败，已经是朋友了 请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败，已经是朋友了 请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        if(old == "none")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败,对方根本没加你21，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败,对方根本没加你，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                        }
                        if(old == "blocked")
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败，黑名单状态，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败，黑名单状态，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }
                        if(old == "pending_out")
                        {
                            if(requestUser(inf).id<peer_id)
                            {
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败,对方根本没加你21，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败,对方根本没加你，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                            else
                            {
                                while (check.FetchNext()) {}
                            // 对方之前加你 
                            SACommand upd(con,
                             "UPDATE t_friend SET status='none' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求成功");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                        }
                        if(old == "pending_in")
                        {
                            if(requestUser(inf).id<peer_id)
                            {
                            while (check.FetchNext()) {}
                            // 对方之前加你
                            SACommand upd(con,
                             "UPDATE t_friend SET status='none' WHERE user_id=:a AND peer_id=:b");

                            if(peer_id<requestUser(inf).id)
                            {
                                upd.Param("a").setAsLong() = peer_id;
                                upd.Param("b").setAsLong() = requestUser(inf).id;
                            }
                            else
                            {
                                upd.Param("b").setAsLong() = peer_id;
                                upd.Param("a").setAsLong() = requestUser(inf).id;
                            }

                            upd.Execute();
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求成功");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                            else
                            {
                                lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败,对方根本没加你22，请注意不要做一些肮脏的事情");
                    
                            backPool(con);
                            //发回json
                    
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败,对方根本没加你，请注意不要做一些肮脏的事情"),res);
                            inf.ctx["body"]=move(res);
                            inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                            inf.ctx["code"]=string("200");
                            inf.ctx["close"]=false;
                            return 1;
                            }
                        }
             
                    }
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败，服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("username="+requestUser(inf).username+" :拒绝好友请求失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","拒绝好友请求失败，服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","authorization, content-type, x-filename","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
        return 1;
    });
    httpserver->setFunction("/api/friends/reject",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    // v0.9.0: device/session management. Tokens remain memory-only; the database
    // stores device metadata and security events, never bearer tokens.
    httpserver->setFunction("/api/devices",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS")
        {
            return k.sendBack("",securityHeaders())?1:-2;
        }
        if(inf.type!="GET" && inf.type!="DELETE") return -2;
        string authorization;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        inf.ctx["authorization"]=authorization;
        if(inf.type=="DELETE")
        {
            string deviceId,mode;
            JsonHelper::getValue(inf.body,deviceId,"value","device_id");
            JsonHelper::getValue(inf.body,mode,"value","mode");
            inf.ctx["device_id"]=sanitizeDeviceId(deviceId);
            inf.ctx["mode"]=sanitizeLabel(mode,32);
        }
        return 1;
    });
    httpserver->setFunction("/api/devices",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const auto index=sessionIndexForBearer(any_cast<string>(inf.ctx["authorization"]));
        const auto session=index?g_state.sessionSnapshot(*index):nullopt;
        if(!session)
        {
            string body;
            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","unauthorized"),body);
            inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); inf.ctx["code"]=string("401");
            return 1;
        }
        inf.ctx["auth_session"]=*session;
        httpserver->putTask(
            [](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                const auto actor=requestUser(inf);
                string body;
                SAConnection *con=getConn();
                if(!con)
                {
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body);
                    inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders(); inf.ctx["code"]=string("503");
                    return 1;
                }
                try
                {
                    if(inf.type=="GET")
                    {
                        unordered_set<string> online;
                        for(const auto &s:g_state.sessionSnapshotsForUser(actor.id))
                            if(s.fd>=0 && !s.device_id.empty()) online.insert(s.device_id);
                        SACommand cmd(con,
                            "SELECT device_id,device_name,user_agent,first_seen_at,last_seen_at,revoked_at "
                            "FROM t_device WHERE user_id=:u ORDER BY last_seen_at DESC,id DESC LIMIT 100");
                        cmd.Param("u").setAsLong()=actor.id;
                        cmd.Execute();
                        string data="[ ]";
                        while(cmd.FetchNext())
                        {
                            const string deviceId=cmd.Field("device_id").asString().GetMultiByteChars();
                            const string name=cmd.Field("device_name").asString().GetMultiByteChars();
                            const string ua=cmd.Field("user_agent").asString().GetMultiByteChars();
                            const long first=cmd.Field("first_seen_at").asLong();
                            const long last=cmd.Field("last_seen_at").asLong();
                            const long revoked=cmd.Field("revoked_at").asLong();
                            const string row=JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson(
                                "device_id",deviceId,"device_name",name,"user_agent",ua,
                                "first_seen_at",first,"last_seen_at",last,"revoked_at",revoked,
                                "online",online.count(deviceId)>0,"current",deviceId==actor.device_id)));
                            data=JsonHelper::jsonAdd(data,row);
                        }
                        backPool(con); con=nullptr;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"current_device_id",actor.device_id,
                            "devices",JsonHelper::toJsonArray(data)),body);
                    }
                    else
                    {
                        const string mode=any_cast<string>(inf.ctx["mode"]);
                        const string requested=any_cast<string>(inf.ctx["device_id"]);
                        vector<string> targets;
                        if(mode=="others")
                        {
                            SACommand cmd(con,
                                "SELECT device_id FROM t_device WHERE user_id=:u AND revoked_at IS NULL AND device_id<>:d");
                            cmd.Param("u").setAsLong()=actor.id;
                            cmd.Param("d").setAsString()=actor.device_id.c_str();
                            cmd.Execute();
                            while(cmd.FetchNext()) targets.push_back(cmd.Field("device_id").asString().GetMultiByteChars());
                        }
                        else if(!requested.empty())
                        {
                            SACommand cmd(con,
                                "SELECT device_id FROM t_device WHERE user_id=:u AND device_id=:d LIMIT 1");
                            cmd.Param("u").setAsLong()=actor.id;
                            cmd.Param("d").setAsString()=requested.c_str();
                            cmd.Execute();
                            if(cmd.FetchNext()) targets.push_back(requested);
                        }
                        backPool(con); con=nullptr;
                        if(targets.empty())
                        {
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","device_not_found"),body);
                            inf.ctx["code"]=string("404");
                        }
                        else
                        {
                            for(const auto &deviceId:targets)
                                revokeAndCloseDeviceSessions(actor.id,deviceId,"user_revoked_device");
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"revoked_count",static_cast<long>(targets.size())),body);
                            inf.ctx["code"]=string("200");
                        }
                    }
                }
                catch(SAException &e)
                {
                    if(con) disconnectDB(con);
                    con=nullptr;
                    if(lf) lf->writeLog("设备 API 数据库错误: "+string(e.ErrText().GetMultiByteChars()));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_error"),body);
                    inf.ctx["code"]=string("500");
                }
                inf.ctx["body"]=body;
                inf.ctx["header"]=securityHeaders();
                if(inf.ctx.find("code")==inf.ctx.end()) inf.ctx["code"]=string("200");
                return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/devices",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),
                          any_cast<string>(inf.ctx["code"]))?1:-2;
    });

    httpserver->setFunction("/api/security/events",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type=="OPTIONS") return k.sendBack("",securityHeaders())?1:-2;
        if(inf.type!="GET") return -2;
        string authorization;
        HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization);
        const auto session=index?g_state.sessionSnapshot(*index):nullopt;
        if(!session)
        {
            string body; JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","unauthorized"),body);
            return k.sendBack(body,securityHeaders(),"401")?1:-2;
        }
        const auto actor=*session;
        httpserver->putTask(
            [actor](HttpServerFDHandler&,HttpRequestInformation &inf)->int
            {
                string body,data="[ ]";
                SAConnection *con=getConn();
                if(!con)
                {
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_unavailable"),body);
                    inf.ctx["code"]=string("503");
                }
                else try
                {
                    SACommand cmd(con,
                        "SELECT event_type,device_id,detail_json,created_at FROM t_security_event "
                        "WHERE user_id=:u ORDER BY created_at DESC,id DESC LIMIT 100");
                    cmd.Param("u").setAsLong()=actor.id;
                    cmd.Execute();
                    while(cmd.FetchNext())
                    {
                        const string row=JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson(
                            "event_type",string(cmd.Field("event_type").asString().GetMultiByteChars()),
                            "device_id",string(cmd.Field("device_id").asString().GetMultiByteChars()),
                            "detail",string(cmd.Field("detail_json").asString().GetMultiByteChars()),
                            "created_at",cmd.Field("created_at").asLong())));
                        data=JsonHelper::jsonAdd(data,row);
                    }
                    backPool(con); con=nullptr;
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",true,"events",JsonHelper::toJsonArray(data)),body);
                    inf.ctx["code"]=string("200");
                }
                catch(SAException &e)
                {
                    if(con) disconnectDB(con);
                    if(lf) lf->writeLog("安全事件查询失败: "+string(e.ErrText().GetMultiByteChars()));
                    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","database_error"),body);
                    inf.ctx["code"]=string("500");
                }
                inf.ctx["body"]=body; inf.ctx["header"]=securityHeaders();
                return 1;
            },k,inf);
        return 0;
    });
    httpserver->setFunction("/api/security/events",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        return k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),
                          any_cast<string>(inf.ctx["code"]))?1:-2;
    });

    httpserver->setFunction("/healthz",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type!="GET" && inf.type!="HEAD") return -2;
        return k.sendBack(inf.type=="HEAD"?string():JsonHelper::createJson(
            "status","ok","version","0.9.0","time",static_cast<long>(sttveil::unixTimeMilliseconds())),
            securityHeaders(),"200")?1:-2;
    });

    httpserver->setFunction("/readyz",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type!="GET" && inf.type!="HEAD") return -2;
        SAConnection *con=getConn();
        if(!con) return k.sendBack(JsonHelper::createJson("status","not_ready","database",false),securityHeaders(),"503")?1:-2;
        try
        {
            SACommand ping(con,"SELECT 1 AS ok"); ping.Execute();
            const bool ready=ping.FetchNext() && ping.Field("ok").asLong()==1;
            backPool(con);
            return k.sendBack(inf.type=="HEAD"?string():JsonHelper::createJson(
                "status",ready?"ready":"not_ready","database",ready,"version","0.9.0"),
                securityHeaders(),ready?"200":"503")?1:-2;
        }
        catch(SAException &e)
        {
            if(lf) lf->writeLog("readiness database check failed: "+string(e.ErrText().GetMultiByteChars()));
            disconnectDB(con);
            return k.sendBack(JsonHelper::createJson("status","not_ready","database",false),securityHeaders(),"503")?1:-2;
        }
    });

    httpserver->setFunction("/api/friends/blocked",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=securityHeaders();
        if(inf.type=="OPTIONS") return k.sendBack("",header)?1:-2;
        if(inf.type!="GET") return -2;
        string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization);
        const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),header,"401")?1:-2;
        SAConnection *con=getConn();
        if(!con) return k.sendBack(JsonHelper::createJson("success",false,"error","database_unavailable"),header,"503")?1:-2;
        try
        {
            SACommand cmd(con,
                "SELECT u.username,u.display_name,u.avatar_url,f.created_at "
                "FROM t_friend f JOIN t_user u ON u.id=CASE WHEN f.user_id=:u THEN f.peer_id ELSE f.user_id END "
                "WHERE f.status='blocked' AND f.blocked_by=:u ORDER BY f.created_at DESC LIMIT 500");
            cmd.Param("u").setAsLong()=actor->id; cmd.Execute();
            string rows="[ ]";
            while(cmd.FetchNext())
            {
                const string row=JsonHelper::createArray(JsonHelper::toJsonArray(JsonHelper::createJson(
                    "username",string(cmd.Field("username").asString().GetMultiByteChars()),
                    "display_name",string(cmd.Field("display_name").asString().GetMultiByteChars()),
                    "avatar_url",string(cmd.Field("avatar_url").asString().GetMultiByteChars()),
                    "blocked_at",string(cmd.Field("created_at").asString().GetMultiByteChars()))));
                rows=JsonHelper::jsonAdd(rows,row);
            }
            backPool(con);
            return k.sendBack(JsonHelper::createJson("success",true,"blocked",JsonHelper::toJsonArray(rows)),header,"200")?1:-2;
        }
        catch(SAException &e)
        {
            if(lf) lf->writeLog("blocked list failed: "+string(e.ErrText().GetMultiByteChars()));
            disconnectDB(con);
            return k.sendBack(JsonHelper::createJson("success",false,"error","database_error"),header,"500")?1:-2;
        }
    });

    httpserver->setFunction("/api/friends/block",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        const string header=securityHeaders();
        if(inf.type=="OPTIONS") return k.sendBack("",header)?1:-2;
        if(inf.type!="POST" && inf.type!="DELETE") return -2;
        string authorization; HttpStringUtil::get_value_header(inf.header,authorization,"Authorization");
        const auto index=sessionIndexForBearer(authorization);
        const auto actor=index?g_state.sessionSnapshot(*index):optional<sttveil::UserSession>{};
        if(!actor) return k.sendBack(JsonHelper::createJson("success",false,"error","unauthorized"),header,"401")?1:-2;
        string username; JsonHelper::getValue(inf.body,username,"value","username"); username=trimCopy(username);
        const long targetId=getUserId(username);
        if(targetId<=0 || targetId==actor->id) return k.sendBack(JsonHelper::createJson("success",false,"error","invalid_user"),header,"400")?1:-2;
        lock_guard<mutex> mutationLock(g_friendMutationMutex);
        SAConnection *con=getConn();
        if(!con) return k.sendBack(JsonHelper::createJson("success",false,"error","database_unavailable"),header,"503")?1:-2;
        bool tx=false;
        try
        {
            const long a=min(actor->id,targetId), b=max(actor->id,targetId);
            SACommand begin(con,"START TRANSACTION"); begin.Execute(); tx=true;
            SACommand lockPair(con,"SELECT status,blocked_by FROM t_friend WHERE user_id=:a AND peer_id=:b FOR UPDATE");
            lockPair.Param("a").setAsLong()=a; lockPair.Param("b").setAsLong()=b; lockPair.Execute();
            const bool exists=lockPair.FetchNext();
            if(inf.type=="POST")
            {
                if(exists)
                {
                    SACommand update(con,"UPDATE t_friend SET status='blocked',blocked_by=:by,created_at=CURRENT_TIMESTAMP WHERE user_id=:a AND peer_id=:b");
                    update.Param("by").setAsLong()=actor->id; update.Param("a").setAsLong()=a; update.Param("b").setAsLong()=b; update.Execute();
                }
                else
                {
                    SACommand insert(con,"INSERT INTO t_friend(user_id,peer_id,status,blocked_by) VALUES(:a,:b,'blocked',:by)");
                    insert.Param("a").setAsLong()=a; insert.Param("b").setAsLong()=b; insert.Param("by").setAsLong()=actor->id; insert.Execute();
                }
            }
            else
            {
                if(!exists || lockPair.Field("status").asString().GetMultiByteChars()!=string("blocked") || lockPair.Field("blocked_by").asLong()!=actor->id)
                    throw SAException(0,"not_blocked_by_actor");
                SACommand update(con,"UPDATE t_friend SET status='none',blocked_by=NULL WHERE user_id=:a AND peer_id=:b AND blocked_by=:by");
                update.Param("a").setAsLong()=a; update.Param("b").setAsLong()=b; update.Param("by").setAsLong()=actor->id; update.Execute();
                if(update.RowsAffected()!=1) throw SAException(0,"unblock_failed");
            }
            SACommand commit(con,"COMMIT"); commit.Execute(); tx=false; backPool(con);
            deleteRelationship(actor->id,targetId);
            sendToUser(actor->id,"{ \"type\": \"friends_refresh\" }");
            sendToUser(targetId,"{ \"type\": \"friends_refresh\" }");
            auditSecurityEvent(actor->id,inf.type=="POST"?"contact_blocked":"contact_unblocked",actor->device_id,
                JsonHelper::createJson("target_user_id",targetId));
            return k.sendBack(JsonHelper::createJson("success",true,"status",inf.type=="POST"?"blocked":"unblocked"),header,"200")?1:-2;
        }
        catch(SAException &e)
        {
            if(tx){ try{SACommand rollback(con,"ROLLBACK");rollback.Execute();}catch(...){} }
            const string raw=e.ErrText().GetMultiByteChars(); disconnectDB(con);
            const bool notBlocked=raw.find("not_blocked_by_actor")!=string::npos;
            return k.sendBack(JsonHelper::createJson("success",false,"error",notBlocked?"not_blocked_by_you":"database_error"),header,notBlocked?"409":"500")?1:-2;
        }
    });

    httpserver->setFunction("/register",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if (inf.type == "OPTIONS")
        {
            if(k.sendBack("",HttpStringUtil::createHeader("Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400")))
                return 1;
            else
                return -2;
            
        }
        else if(inf.type == "POST")
        {
            httpserver->putTask(
                [](HttpServerFDHandler& k, HttpRequestInformation& inf) -> int {
                    inf.ctx["ok"]=false;
                    
                    //解析json数据
                    string username="";
                    string password="";
                    string publickey="";
                    string privatekey="";

                    string password_kdf="";
                    string password_iterations="";
                    string password_salt="";
                    string password_hash="";

                    string pubkey_alg="";
                    string pubkey_curve="";
                    string pubkey_spki="";

                    string prikey_kdf="";
                    string prikey_iterations="";
                    string prikey_salt="";
                    string prikey_cipher="";
                    string prikey_iv="";
                    string prikey_ciphertext="";

                    long password_iterations_num;
                    long prikey_iterations_num;

                    JsonHelper::getValue(inf.body,username,"value","username");
                    username=trimCopy(username);

                    JsonHelper::getValue(inf.body,password,"value","passwordHash");
                    JsonHelper::getValue(password,password_kdf,"value","kdf");
                    JsonHelper::getValue(password,password_iterations,"value","iterations");
                    JsonHelper::getValue(password,password_salt,"value","salt");
                    JsonHelper::getValue(password,password_hash,"value","hash");

                    JsonHelper::getValue(inf.body,privatekey,"value","encryptedPrivateKey");
                    JsonHelper::getValue(privatekey,prikey_kdf,"value","kdf");
                    JsonHelper::getValue(privatekey,prikey_iterations,"value","iterations");
                    JsonHelper::getValue(privatekey,prikey_salt,"value","salt");
                    JsonHelper::getValue(privatekey,prikey_cipher,"value","cipher");
                    JsonHelper::getValue(privatekey,prikey_iv,"value","iv");
                    JsonHelper::getValue(privatekey,prikey_ciphertext,"value","ciphertext");


                    JsonHelper::getValue(inf.body,publickey,"value","publicKey");
                    JsonHelper::getValue(publickey,pubkey_alg,"value","alg");
                    JsonHelper::getValue(publickey,pubkey_curve,"value","curve");
                    JsonHelper::getValue(publickey,pubkey_spki,"value","spki");

                    NumberStringConvertUtil::toLong(password_iterations,password_iterations_num);
                    NumberStringConvertUtil::toLong(prikey_iterations,prikey_iterations_num);
                    if(!isValidNewUsername(username)||password_iterations_num<200000||password_iterations_num>2000000||
                       prikey_iterations_num<200000||prikey_iterations_num>2000000||
                       password_kdf!="PBKDF2-HMAC-SHA256"||prikey_kdf!="PBKDF2-HMAC-SHA256"||
                       prikey_cipher!="AES-256-GCM"||pubkey_alg!="ECDH"||pubkey_curve!="P-256"||
                       !sttveil::isBase64DecodedSize(password_salt,16)||
                       !sttveil::isBase64DecodedSize(password_hash,32)||
                       !sttveil::isValidP256SpkiBase64(pubkey_spki)||
                       !sttveil::isBase64DecodedSize(prikey_salt,16)||
                       !sttveil::isBase64DecodedSize(prikey_iv,12)||
                       !sttveil::isBase64DecodedSizeRange(prikey_ciphertext,64,16384))
                    {
                        lf->writeLog("注册失败，数据不合法");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","数据不合法，请勿做一些肮脏的事情。"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=true;
                        return 1;
                        //严重错误 必须关掉连接 说明他绕过了前端
                
                    }

                    //if (userId.size() > 64)
                    //{
                    //    lf->writeLog("注册失败，username 过长");
                    //    string res;
                    //    JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","用户名过长"),res);
                    //    k.sendBack(res,HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin","https://stephentaam.github.io","Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400"));
                        //严重错误 必须关掉连接 说明他绕过了前端
                    //    return -2;
                    //}

                    //插入到数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("注册失败，没能获取到数据库连接池的连接");
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                    SACommand cmd(con,
                        "INSERT INTO t_user ("
                        "username, "
                        "password_kdf, password_iterations, password_salt, password_hash, "
                        "pubkey_alg, pubkey_curve, pubkey_spki, "
                        "prikey_kdf, prikey_iterations, prikey_salt, prikey_cipher, prikey_iv, prikey_ciphertext"
                        ") VALUES ("
                        ":username, "
                        ":password_kdf, :password_iterations, :password_salt, :password_hash, "
                        ":pubkey_alg, :pubkey_curve, :pubkey_spki, "
                        ":prikey_kdf, :prikey_iterations, :prikey_salt, :prikey_cipher, :prikey_iv, :prikey_ciphertext"
                        ")"
                    );
                    cmd.Param("username").setAsString() = username.c_str();

                    /* password hash */
                    cmd.Param("password_kdf").setAsString()        = password_kdf.c_str();
                    cmd.Param("password_iterations").setAsLong()   = password_iterations_num;
                    cmd.Param("password_salt").setAsString()       = password_salt.c_str();
                    cmd.Param("password_hash").setAsString()       = password_hash.c_str();

                    /* public key */
                    cmd.Param("pubkey_alg").setAsString()   = pubkey_alg.c_str();
                    cmd.Param("pubkey_curve").setAsString() = pubkey_curve.c_str();
                    cmd.Param("pubkey_spki").setAsString()  = pubkey_spki.c_str();

                    /* encrypted private key */
                    cmd.Param("prikey_kdf").setAsString()        = prikey_kdf.c_str();
                    cmd.Param("prikey_iterations").setAsLong()   = prikey_iterations_num;
                    cmd.Param("prikey_salt").setAsString()       = prikey_salt.c_str();
                    cmd.Param("prikey_cipher").setAsString()     = prikey_cipher.c_str();
                    cmd.Param("prikey_iv").setAsString()         = prikey_iv.c_str();
                    cmd.Param("prikey_ciphertext").setAsString() = prikey_ciphertext.c_str();

                    cmd.Execute();
                    while (cmd.FetchNext()) {}

                    lf->writeLog("注册成功，username="+username);
                    //if(k.sendBack("{\"success\":true}",HttpStringUtil::createHeader("Connection","keep-alive","Content-Type","application/json; charset=utf-8")))
                    inf.ctx["body"]=JsonHelper::createJson("success",true);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        
                        SACommand idCmd(con,"SELECT LAST_INSERT_ID()");
                        idCmd.Execute();
                        if(!idCmd.FetchNext()) throw SAException(0,"registered user id read failed");
                        inf.ctx["ok"]=true;
                        inf.ctx["username"]=username;
                        long di=idCmd.Field(1).asLong();
                        inf.ctx["id"] = move(di);
                        inf.ctx["kty"]=move(pubkey_alg);
                        inf.ctx["crv"]=move(pubkey_curve);
                        inf.ctx["spki"]=move(pubkey_spki);
                    backPool(con);
                    return 1;
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("注册失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误，请再次尝试"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        return 1;
                        }

                        // ===== 2️⃣ username 重复（唯一索引）=====
                        if (native == 1062)
                        {
                            lf->writeLog("注册失败，用户名已存在 username="+username);
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","用户名已存在"),res);
                            
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                            backPool(con);
                            return 1;
                         }

                        // ===== 3️⃣ 字段长度不匹配（兜底）=====
                        if (native == 1406) // Data too long for column
                        {
                            lf->writeLog("注册失败，username 过长");
                            string res;
                            JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","用户名过长"),res);
                            inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=true;
                            backPool(con);
                            //严重错误 必须关掉连接 说明他绕过了前端
                            return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("注册失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        string res;
                        JsonHelper::jsonToUTF8(JsonHelper::createJson("success",false,"error","服务器错误"),res);
                        inf.ctx["body"]=move(res);
                        inf.ctx["header"]=HttpStringUtil::createHeader("Content-Type","application/json; charset=utf-8","Access-Control-Allow-Origin",g_httpCfg.cors_allow_origin.c_str(),"Access-Control-Allow-Methods","GET, POST, OPTIONS","Access-Control-Allow-Headers","content-type","Access-Control-Max-Age","86400");
                        inf.ctx["code"]=string("200");
                        inf.ctx["close"]=false;
                        //backPool(con);
                        disconnectDB(con);
                        return 1;
                    }
                    
                },
                k,
                inf
            );
            return 0;
        }
        else
            return -2;
    });
    httpserver->setFunction("/register",[](HttpServerFDHandler &k,HttpRequestInformation &inf)->int
    {
        if(inf.type == "POST")
        {
            //修改内存
            if(any_cast<bool>(inf.ctx["ok"]))
                addUser(any_cast<string>(inf.ctx["username"]),any_cast<long>(inf.ctx["id"]),"/resources/avatars/default.png",any_cast<string>(inf.ctx["kty"]),any_cast<string>(inf.ctx["crv"]),any_cast<string>(inf.ctx["spki"]));
            if(any_cast<bool>(inf.ctx["close"])==false)
            {
                if(!k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"])))
                    return -2;
                return 1;
            }
            else
            {
                k.sendBack(any_cast<string>(inf.ctx["body"]),any_cast<string>(inf.ctx["header"]),any_cast<string>(inf.ctx["code"]));
                return -2;
            }
        }
        return 1;
    });
    if(!httpserver->startListen(g_httpCfg.listen_port, g_httpCfg.listen_threads))
    {
        lf->writeLog("启动失败: HTTP 端口监听失败");
        return 1;
    }


    wsserver = new WebSocketServer(
        g_wsCfg.maxFD,
        g_wsCfg.buffer_size_kb,
        g_wsCfg.finishQueue_cap,
        g_wsCfg.security_open,
        g_wsCfg.connectionNumLimit,
        g_wsCfg.connectionSecs,
        g_wsCfg.connectionTimes,
        g_wsCfg.requestSecs,
        g_wsCfg.requestTimes,
        g_wsCfg.checkFrequency,
        g_wsCfg.connectionTimeout
    );
    wsserver->setGracefulShutdownTimeout(5000);
    if(!wsserver->setTLS(
        g_wsCfg.tls_cert.c_str(),
        g_wsCfg.tls_key.c_str(),
        g_wsCfg.tls_pwd.c_str()
    ))
    {
        lf->writeLog("启动失败: WebSocket TLS 配置无效");
        return 1;
    }

    // 登录为两阶段协议；分别限流，避免枚举和暴力尝试拖垮 PBKDF2 客户端/数据库。
    wsserver->setPathLimit("login_start",10,60);
    wsserver->setPathLimit("login",10,60);
    wsserver->setPathLimit("resume",30,60);

    //设置连上来后就覆盖为未登陆
    wsserver->setStartFunction([](WebSocketServerFDHandler &,WebSocketFDInformation &inf)->bool
    {
        g_state.removeSession(inf.fd);
        clearLoginChallenge(inf.fd);
        return true;
    });

    /*
     * WebSocket：全局兜底处理函数
     */
    wsserver->setGlobalSolveFunction(
        [](WebSocketServerFDHandler& k, WebSocketFDInformation&) -> bool {
            return k.sendMessage(JsonHelper::createJson(
                "type","error",
                "success",false,
                "error","unknown_message_type"));
        }
    );
    /*
     * WebSocket：提取 key
     */
    wsserver->setGetKeyFunction(
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {

            wsserver->putTask(
                [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
                    string type="";
                    JsonHelper::getValue(inf.message,type,"value","type");
                    if(type=="")
                        return -2;
                    inf.ctx["key"]=move(type);
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );
    wsserver->setFunction(
        "ping",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            k.sendMessage("pong");
            return 1;
        }
    );

    wsserver->setFunction(
        "logout",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            g_state.removeSession(inf.fd);
            clearLoginChallenge(inf.fd);
            k.sendMessage(JsonHelper::createJson("type","logout_result","success",true));
            return -2;
        }
    );

    wsserver->setFunction(
         "login_start",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            wsserver->putTask(
                [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
                    //解析json
                    clearLoginChallenge(inf.fd);
                    string username="";
                    JsonHelper::getValue(inf.message,username,"value","username");
                    if(username.empty() || username.size()>64)
                        return -2;//肮脏
                    //查数据库
                    string password_kdf;
                    long password_iterations_num;
                    string password_salt;
                    string verifier_base64;
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("login_start失败，没能获取到数据库连接池的连接");
                        
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","服务器错误");
                        inf.ctx["close"]=false;
                        return 1;
                    }
                    try
                    {
                    SACommand cmd(con,
                        "SELECT password_kdf, password_iterations, password_salt, password_hash "
                        "FROM t_user "
                        "WHERE username = :username"
                    );
                    
                    cmd.Param("username").setAsString() = username.c_str();
                    cmd.Execute();
                    if(!cmd.FetchNext())
                    {
                        // 不在 challenge 阶段泄露账号是否存在。返回同成本的虚假参数，
                        // 后续 login 仍只会得到统一的“用户信息有误”。
                        password_kdf="PBKDF2-HMAC-SHA256";
                        password_iterations_num=200000;
                        password_salt=sttveil::randomBase64(16);
                        verifier_base64=sttveil::randomBase64(32);
                        if(password_salt.empty() || verifier_base64.empty())
                            throw SAException(0,"fake login challenge random generation failed");
                        lf->writeLog("login_start完成，username="+username);
                    }
                    else
                    {
                        password_kdf=cmd.Field("password_kdf").asString().GetMultiByteChars();
                        password_iterations_num=cmd.Field("password_iterations").asLong();
                        password_salt=cmd.Field("password_salt").asString().GetMultiByteChars();
                        verifier_base64=cmd.Field("password_hash").asString().GetMultiByteChars();
                        lf->writeLog("login_start完成，username="+username);
                    }
                    const string nonce=sttveil::randomBase64(32);
                    if(nonce.empty()) throw SAException(0,"login nonce generation failed");
                    backPool(con);
                    con=nullptr;
                    {
                        lock_guard<mutex> lock(g_loginChallengeMutex);
                        g_loginChallenges[inf.fd]=PendingLoginChallenge{
                            username,nonce,verifier_base64,
                            static_cast<long>(sttveil::unixTimeMilliseconds()+120000)};
                    }
                    // Only a one-time HMAC proof is sent back by the client; the reusable
                    // password verifier is never transmitted during login.
                    inf.ctx["message"]=JsonHelper::createJson(
                        "type","login_challenge","proof_version",1,"proof_alg","HMAC-SHA256",
                        "nonce",nonce,
                        "passwordHash",JsonHelper::toJsonArray(JsonHelper::createJson(
                            "kdf",password_kdf,"iterations",static_cast<int64_t>(password_iterations_num),"salt",password_salt)));
                    inf.ctx["close"]=false;
                    return 1;
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("login_start失败，数据库连接异常 .关闭这个连接下次重连。");
                            if(con) disconnectDB(con);
                            con=nullptr;
                            inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","服务器错误，请再次尝试");
                            inf.ctx["close"]=false;
                        }
                        else
                        {
                            // ===== 4️⃣ 其他 SQL 错误 =====
                            lf->writeLog("login_start失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                            if(con) disconnectDB(con);
                            con=nullptr;
                            inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","服务器错误");
                            inf.ctx["close"]=false;
                        }
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );
    wsserver->setFunction(
        "login_start",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {

            if(!k.sendMessage(any_cast<string>(inf.ctx["message"])))
            {
                return -2;
            }
            if(any_cast<bool>(inf.ctx["close"]))
                return -2;
            else
                return 1;
        }
    );

    wsserver->setFunction(
         "login",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            wsserver->putTask(
                [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
                    //解析json
                    string username;
                    string proofObject;
                    string proofNonce;
                    string proofBase64;
                    string proofVersionText;
                    string device_id;
                    string device_name;

                    JsonHelper::getValue(inf.message,username,"value","username");
                    JsonHelper::getValue(inf.message,device_id,"value","device_id");
                    JsonHelper::getValue(inf.message,device_name,"value","device_name");
                    JsonHelper::getValue(inf.message,proofObject,"value","passwordProof");
                    JsonHelper::getValue(proofObject,proofNonce,"value","nonce");
                    JsonHelper::getValue(proofObject,proofBase64,"value","proof");
                    JsonHelper::getValue(proofObject,proofVersionText,"value","version");
                    const string user_agent=extractHeaderValue(inf.header,"User-Agent");
                    device_id=sanitizeDeviceId(device_id);
                    device_name=sanitizeLabel(device_name,128);
                    if(device_id.empty())
                    {
                        const string digest=sttveil::sha256Hex(username+"\n"+user_agent);
                        device_id="legacy-"+(digest.empty()?to_string(inf.fd):digest.substr(0,32));
                    }
                    if(device_name.empty()) device_name="Web Browser";

                    long proofVersion=0;
                    NumberStringConvertUtil::toLong(proofVersionText,proofVersion);
                    if(username.empty() || proofNonce.empty() || proofVersion!=1 ||
                       !sttveil::isBase64DecodedSize(proofBase64,32))
                        return -2;
                    const auto challenge=consumeLoginChallenge(inf.fd,username,proofNonce);
                    if(!challenge)
                    {
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","用户信息有误");
                        inf.ctx["close"]=false;
                        inf.ctx["isLog"]=false;
                        return 1;
                    }
                    const string proofMessage="STTVeil login proof v1\n"+username+"\n"+proofNonce+"\n"+device_id;
                    const string expectedProof=sttveil::hmacSha256Base64(challenge->verifier_base64,proofMessage);
                    if(expectedProof.empty() || !sttveil::constantTimeEqual(expectedProof,proofBase64))
                    {
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","用户信息有误");
                        inf.ctx["close"]=false;
                        inf.ctx["isLog"]=false;
                        return 1;
                    }
                    //查数据库
                    SAConnection *con=getConn();
                    if(con==nullptr)
                    {
                        lf->writeLog("login失败，没能获取到数据库连接池的连接");
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","服务器错误");
                        inf.ctx["close"]=false;
                        inf.ctx["isLog"]=false;
                        return 1;
                    }
                    try
                    {
                    SACommand cmd(con,
                        "SELECT id,display_name,avatar_url,pubkey_alg,pubkey_curve,pubkey_spki,prikey_kdf,prikey_iterations,prikey_salt,prikey_cipher,prikey_iv,prikey_ciphertext,password_hash "
                        "FROM t_user "
                        "WHERE username = :username"
                    );
                    
                    cmd.Param("username").setAsString() = username.c_str();
                    cmd.Execute();
                    if(!cmd.FetchNext() ||
                       !sttveil::constantTimeEqual(
                           string(cmd.Field("password_hash").asString().GetMultiByteChars()),
                           challenge->verifier_base64))
                    {
                        lf->writeLog("login失败 username="+username);
                        backPool(con);
        
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","用户信息有误");
                        inf.ctx["close"]=false;
                        inf.ctx["isLog"]=false;
                        return 1;
                    }
                    long id=cmd.Field("id").asLong();
                    string display_name=cmd.Field("display_name").asString().GetMultiByteChars();
                    if(display_name.empty()) display_name=username;
                    string avatar_url=cmd.Field("avatar_url").asString().GetMultiByteChars();
                    string pubkey_alg = cmd.Field("pubkey_alg").asString().GetMultiByteChars();
                    string pubkey_curve = cmd.Field("pubkey_curve").asString().GetMultiByteChars();
                    string pubkey_spki = cmd.Field("pubkey_spki").asString().GetMultiByteChars();
                    string prikey_kdf = cmd.Field("prikey_kdf").asString().GetMultiByteChars();
                    long prikey_iterations_num = cmd.Field("prikey_iterations").asLong();
                    string prikey_salt = cmd.Field("prikey_salt").asString().GetMultiByteChars();
                    string prikey_cipher = cmd.Field("prikey_cipher").asString().GetMultiByteChars();
                    string prikey_iv = cmd.Field("prikey_iv").asString().GetMultiByteChars();
                    string prikey_ciphertext = cmd.Field("prikey_ciphertext").asString().GetMultiByteChars();
                    const bool validCryptoRecord=
                        pubkey_alg=="ECDH" && pubkey_curve=="P-256" &&
                        sttveil::isValidP256SpkiBase64(pubkey_spki) &&
                        prikey_kdf=="PBKDF2-HMAC-SHA256" &&
                        prikey_iterations_num>=200000 && prikey_iterations_num<=2000000 &&
                        prikey_cipher=="AES-256-GCM" &&
                        sttveil::isBase64DecodedSize(prikey_salt,16) &&
                        sttveil::isBase64DecodedSize(prikey_iv,12) &&
                        sttveil::isBase64DecodedSizeRange(prikey_ciphertext,64,16384);
                    if(!validCryptoRecord)
                    {
                        lf->writeLog("login拒绝：用户密钥记录损坏 username="+username);
                        backPool(con);
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","账户密钥记录损坏");
                        inf.ctx["close"]=false;
                        inf.ctx["isLog"]=false;
                        return 1;
                    }

                    const long device_now=static_cast<long>(sttveil::unixTimeMilliseconds());
                    SACommand deviceCmd(con,
                        "INSERT INTO t_device(user_id,device_id,device_name,user_agent,first_seen_at,last_seen_at,revoked_at) "
                        "VALUES(:u,:d,:n,:a,:t,:t,NULL) "
                        "ON DUPLICATE KEY UPDATE device_name=VALUES(device_name),user_agent=VALUES(user_agent),"
                        "last_seen_at=VALUES(last_seen_at),revoked_at=NULL");
                    deviceCmd.Param("u").setAsLong()=id;
                    deviceCmd.Param("d").setAsString()=device_id.c_str();
                    deviceCmd.Param("n").setAsString()=device_name.c_str();
                    deviceCmd.Param("a").setAsString()=user_agent.c_str();
                    deviceCmd.Param("t").setAsLong()=device_now;
                    deviceCmd.Execute();

                    backPool(con);
                    con=nullptr;
                    enforceDeviceLimit(id,device_id);
                    auditSecurityEvent(id,"login_success",device_id,
                        JsonHelper::createJson("device_name",device_name));
                    //发回json
                        //生成随机httptoken
                    string http_token=sttveil::makeOpaqueId("sttv_");
                    const long token_expires_at=static_cast<long>(sttveil::unixTimeMilliseconds()+g_authCfg.token_ttl_seconds*1000LL);
                    lf->writeLog("login成功，username="+username+", token="+sttveil::redactSecret(http_token)+", id="+to_string(id));
                    inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",true,"avatar_url",avatar_url,"display_name",display_name,"device_id",device_id,"device_name",device_name,"http_token",http_token,"token_expires_at",token_expires_at,"publicKey",JsonHelper::toJsonArray(JsonHelper::createJson("alg",pubkey_alg,"curve",pubkey_curve,"spki",pubkey_spki)),"encryptedPrivateKey",JsonHelper::toJsonArray(JsonHelper::createJson("kdf",prikey_kdf,"iterations",prikey_iterations_num,"salt",prikey_salt,"cipher",prikey_cipher,"iv",prikey_iv,"ciphertext",prikey_ciphertext)));
                    inf.ctx["token_expires_at"]=token_expires_at;
                    inf.ctx["close"]=false;
                    inf.ctx["isLog"]=true;
                    inf.ctx["id"]=id;
                    inf.ctx["token"]=move(http_token);
                    inf.ctx["username"]=move(username);
                    inf.ctx["avatar_url"]=move(avatar_url);
                    inf.ctx["display_name"]=move(display_name);
                    inf.ctx["device_id"]=move(device_id);
                    inf.ctx["device_name"]=move(device_name);
                    inf.ctx["user_agent"]=move(user_agent);
                    inf.ctx["pubkey_alg"]=move(pubkey_alg);
                    inf.ctx["pubkey_curve"]=move(pubkey_curve);
                    inf.ctx["pubkey_spki"]=move(pubkey_spki);
                    return 1;
                    }
                    catch (SAException &e)
                    {
                        long native = e.ErrNativeCode();

                        // ===== 1️⃣ 数据库连接 / 端口 / 断链问题 =====
                        if (native == 2006 || native == 2013 || native == 2055)
                        {
                            lf->writeLog("login失败，数据库连接异常 .关闭这个连接下次重连。");
                            disconnectDB(con);
                            inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","服务器错误，请再次尝试");
                            inf.ctx["close"]=false;
                            inf.ctx["isLog"]=false;
                            return 1;
                        }

                        // ===== 4️⃣ 其他 SQL 错误 =====
                        lf->writeLog("login失败，SQL 错误  msg="+string(e.ErrText().GetMultiByteChars()));
                        //backPool(con);
                        disconnectDB(con);
                        inf.ctx["message"]=JsonHelper::createJson("type","login_result","success",false,"error","服务器错误");
                        inf.ctx["close"]=false;
                        inf.ctx["isLog"]=false;
                        return 1;
                    }
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );
    
    wsserver->setFunction(
        "login",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            if(any_cast<bool>(inf.ctx["isLog"])==true)
            {
                userInf sessionInfo;
                sessionInfo.fd=inf.fd;
                sessionInfo.id=any_cast<long>(inf.ctx["id"]);
                sessionInfo.token=any_cast<string>(inf.ctx["token"]);
                sessionInfo.username=any_cast<string>(inf.ctx["username"]);
                sessionInfo.avatar_url=any_cast<string>(inf.ctx["avatar_url"]);
                sessionInfo.kty=any_cast<string>(inf.ctx["pubkey_alg"]);
                sessionInfo.crv=any_cast<string>(inf.ctx["pubkey_curve"]);
                sessionInfo.spki=any_cast<string>(inf.ctx["pubkey_spki"]);
                sessionInfo.display_name=any_cast<string>(inf.ctx["display_name"]);
                sessionInfo.device_id=any_cast<string>(inf.ctx["device_id"]);
                sessionInfo.device_name=any_cast<string>(inf.ctx["device_name"]);
                sessionInfo.user_agent=any_cast<string>(inf.ctx["user_agent"]);
                sessionInfo.token_expires_at_ms=any_cast<long>(inf.ctx["token_expires_at"]);
                g_state.registerSession(inf.fd,std::move(sessionInfo));
            }
            if(!k.sendMessage(any_cast<string>(inf.ctx["message"])))
            {
                return -2;
            }
            if(any_cast<bool>(inf.ctx["close"]))
                return -2;
            else
                return 1;
            return 1;
        }
    );

    
    wsserver->setFunction(
        "resume",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            string token,deviceId,deviceName;
            JsonHelper::getValue(inf.message,token,"value","http_token");
            JsonHelper::getValue(inf.message,deviceId,"value","device_id");
            JsonHelper::getValue(inf.message,deviceName,"value","device_name");
            deviceId=sanitizeDeviceId(deviceId);
            deviceName=sanitizeLabel(deviceName,128);
            const auto oldIndex=g_state.indexForToken(token);
            if(!oldIndex)
            {
                k.sendMessage(JsonHelper::createJson("type","resume_result","success",false,"error","会话已过期，请重新登录"));
                return 1;
            }
            auto snapshot=g_state.sessionSnapshot(*oldIndex);
            if(!snapshot)
            {
                k.sendMessage(JsonHelper::createJson("type","resume_result","success",false,"error","会话无效，请重新登录"));
                return 1;
            }
            if(!deviceId.empty() && !snapshot->device_id.empty() && deviceId!=snapshot->device_id)
            {
                auditSecurityEvent(snapshot->id,"resume_device_mismatch",deviceId,
                    JsonHelper::createJson("expected_device_id",snapshot->device_id));
                k.sendMessage(JsonHelper::createJson("type","resume_result","success",false,
                    "error","设备身份不匹配，请重新登录"));
                return 1;
            }
            const long previousIndex=*oldIndex;
            g_state.removeSession(previousIndex);
            snapshot->fd=inf.fd;
            snapshot->detached_expires_at_ms=0;
            if(!deviceId.empty()) snapshot->device_id=deviceId;
            if(!deviceName.empty()) snapshot->device_name=deviceName;
            const string ua=extractHeaderValue(inf.header,"User-Agent");
            if(!ua.empty()) snapshot->user_agent=ua;
            g_state.registerSession(inf.fd,*snapshot);
            if(previousIndex>=0 && previousIndex!=inf.fd) wsserver->close(previousIndex);

            string responseToken=snapshot->token;
            long responseExpires=static_cast<long>(snapshot->token_expires_at_ms);
            if(g_authCfg.rotate_token_on_resume)
            {
                const string rotated=sttveil::makeOpaqueId("sttv_");
                const long expires=static_cast<long>(sttveil::unixTimeMilliseconds()+
                    g_authCfg.token_ttl_seconds*1000LL);
                if(!rotated.empty() && g_state.rotateSessionToken(inf.fd,rotated,expires))
                {
                    responseToken=rotated;
                    responseExpires=expires;
                    snapshot->token=rotated;
                    snapshot->token_expires_at_ms=expires;
                }
            }
            g_state.touchSession(inf.fd);
            upsertDeviceRecord(*snapshot);
            auditSecurityEvent(snapshot->id,"session_resumed",snapshot->device_id);
            k.sendMessage(JsonHelper::createJson(
                "type","resume_result",
                "success",true,
                "username",snapshot->username,
                "display_name",snapshot->display_name,
                "avatar_url",snapshot->avatar_url,
                "device_id",snapshot->device_id,
                "device_name",snapshot->device_name,
                "http_token",responseToken,
                "token_expires_at",responseExpires,
                "publicKey",JsonHelper::toJsonArray(JsonHelper::createJson(
                    "alg",snapshot->kty,"curve",snapshot->crv,"spki",snapshot->spki))));
            return 1;
        }
    );

    wsserver->setFunction(
        "chat_send",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            const auto sender=g_state.sessionSnapshot(inf.fd);
            if(!sender)
            {
                k.sendMessage(JsonHelper::createJson("type","chat_send","success",false,"error","没有登陆"));
                return 1;
            }
            wsserver->putTask(
                [](WebSocketServerFDHandler&, WebSocketFDInformation& inf) -> int {
                    const auto sender=g_state.sessionSnapshot(inf.fd);
                    if(!sender)
                    {
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("没有登陆");
                        return 1;
                    }
                    string to,clientTsText,clientMessageId,payload,kind,iv,ciphertext,fileUrl;
                    JsonHelper::getValue(inf.message,to,"value","to");
                    JsonHelper::getValue(inf.message,clientTsText,"value","ts");
                    JsonHelper::getValue(inf.message,clientMessageId,"value","client_msg_id");
                    JsonHelper::getValue(inf.message,payload,"value","payload");
                    JsonHelper::getValue(payload,kind,"value","kind");
                    JsonHelper::getValue(payload,iv,"value","iv");
                    JsonHelper::getValue(payload,ciphertext,"value","ciphertext");
                    JsonHelper::getValue(payload,fileUrl,"value","file_url");

                    long clientTs=0;
                    NumberStringConvertUtil::toLong(clientTsText,clientTs);
                    if(clientMessageId.empty()) clientMessageId=sttveil::makeOpaqueId("legacy_");
                    const bool kindOk=sttveil::isAllowedMessageKind(kind);
                    const bool payloadOk=!iv.empty() && ((kind=="text" && !ciphertext.empty()) ||
                                         ((kind=="image" || kind=="file") &&
                                          !fileUrl.empty() && sttveil::isValidEncryptedFileUrl(fileUrl)));
                    if(to.empty() || !kindOk || !payloadOk || payload.size()>128*1024 ||
                       !sttveil::isValidClientMessageId(clientMessageId))
                    {
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("数据格式不对");
                        inf.ctx["client_msg_id"]=clientMessageId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["to"]=to;
                        return 1;
                    }
                    const long peerId=getUserId(to);
                    if(peerId<=0 || getRelationship(sender->id,peerId)!=1)
                    {
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string(peerId<=0?"用户不存在":"好友关系不存在");
                        inf.ctx["client_msg_id"]=clientMessageId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["to"]=to;
                        return 1;
                    }
                    if((kind=="image" || kind=="file") && !canAccessEncryptedFile(sender->id,fileUrl))
                    {
                        inf.ctx["close"]=false;
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("file_access_denied");
                        inf.ctx["client_msg_id"]=clientMessageId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["to"]=to;
                        return 1;
                    }
                    string rawPayload;
                    if(!extractJsonObjectField(inf.message,"payload",rawPayload)) rawPayload=payload;
                    const long serverTs=static_cast<long>(sttveil::unixTimeMilliseconds());
                    inf.ctx["close"]=false;
                    inf.ctx["ok"]=false;
                    inf.ctx["from_id"]=sender->id;
                    inf.ctx["from_username"]=sender->username;
                    inf.ctx["to_id"]=peerId;
                    inf.ctx["to"]=to;
                    inf.ctx["payload_raw"]=rawPayload;
                    inf.ctx["file_url"]=(kind=="image" || kind=="file")?fileUrl:string("");
                    inf.ctx["client_msg_id"]=clientMessageId;
                    inf.ctx["client_ts"]=clientTs;
                    inf.ctx["server_ts"]=serverTs;
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );

    wsserver->setFunction(
        "chat_send",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            auto errorIt=inf.ctx.find("error");
            if(errorIt!=inf.ctx.end()) return 1;
            wsserver->putTask(
                [](WebSocketServerFDHandler&, WebSocketFDInformation& inf) -> int {
                    string dbErr;
                    MYSQL *con=connectDBNative(dbErr);
                    if(!con)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=dbErr.empty()?string("数据库连接失败"):dbErr;
                        return 1;
                    }
                    auto escape=[&](const string &src){
                        string out(src.size()*2+1,'\0');
                        const unsigned long n=mysql_real_escape_string(con,out.data(),src.data(),static_cast<unsigned long>(src.size()));
                        out.resize(n);
                        return out;
                    };
                    auto fail=[&](const string &error,bool rollback)->int{
                        if(rollback) mysql_query(con,"ROLLBACK");
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=error;
                        mysql_close(con);
                        return 1;
                    };
                    const long fromId=any_cast<long>(inf.ctx["from_id"]);
                    const long toId=any_cast<long>(inf.ctx["to_id"]);
                    const long proposedServerTs=any_cast<long>(inf.ctx["server_ts"]);
                    const string clientMessageId=any_cast<string>(inf.ctx["client_msg_id"]);
                    const string fileUrl=inf.ctx.count("file_url")?any_cast<string>(inf.ctx["file_url"]):string("");
                    const string messageUid=sttveil::makeOpaqueId("msg_");
                    if(mysql_query(con,"START TRANSACTION")!=0)
                        return fail(mysql_error(con),false);

                    const string sql=
                        "INSERT INTO t_message(from_id,to_id,payload_json,ts,message_uid,client_msg_id,server_ts) VALUES("+
                        to_string(fromId)+","+to_string(toId)+",'{}',"+
                        to_string(proposedServerTs)+",'"+escape(messageUid)+"','"+escape(clientMessageId)+"',"+
                        to_string(proposedServerTs)+") ON DUPLICATE KEY UPDATE id=LAST_INSERT_ID(id)";
                    if(mysql_query(con,sql.c_str())!=0)
                        return fail(mysql_error(con),true);

                    const long messageId=static_cast<long>(mysql_insert_id(con));
                    const bool deduplicated=mysql_affected_rows(con)==0;
                    long persistedServerTs=proposedServerTs;
                    string peerMessage;
                    if(deduplicated)
                    {
                        const string selectExisting=
                            "SELECT payload_json,COALESCE(NULLIF(server_ts,0),ts) FROM t_message WHERE id="+
                            to_string(messageId)+" LIMIT 1";
                        if(mysql_query(con,selectExisting.c_str())!=0)
                            return fail(mysql_error(con),true);
                        MYSQL_RES *existing=mysql_store_result(con);
                        MYSQL_ROW row=existing?mysql_fetch_row(existing):nullptr;
                        unsigned long *lengths=existing?mysql_fetch_lengths(existing):nullptr;
                        if(!row || !row[0] || !lengths)
                        {
                            if(existing) mysql_free_result(existing);
                            return fail("去重消息读取失败",true);
                        }
                        peerMessage.assign(row[0],lengths[0]);
                        if(row[1]) NumberStringConvertUtil::toLong(string(row[1],lengths[1]),persistedServerTs);
                        mysql_free_result(existing);
                    }
                    else
                    {
                        peerMessage=JsonHelper::createJson(
                            "from",any_cast<string>(inf.ctx["from_username"]),
                            "type","chat_recv",
                            "client_msg_id",clientMessageId,
                            "client_ts",any_cast<long>(inf.ctx["client_ts"]),
                            "server_ts",persistedServerTs,
                            "ts",persistedServerTs,
                            "message_id",messageId,
                            "payload",JsonHelper::toJsonArray(any_cast<string>(inf.ctx["payload_raw"])));
                        const string update="UPDATE t_message SET payload_json='"+escape(peerMessage)+"' WHERE id="+to_string(messageId);
                        if(mysql_query(con,update.c_str())!=0)
                            return fail(mysql_error(con),true);
                    }
                    if(!deduplicated && !fileUrl.empty())
                    {
                        const string escapedUrl=escape(fileUrl);
                        const string grantSql=
                            "INSERT IGNORE INTO t_file_grant(file_url,scope_type,scope_id,created_by,created_at) VALUES" 
                            "('"+escapedUrl+"','user',"+to_string(fromId)+","+to_string(fromId)+","+to_string(persistedServerTs)+")," 
                            "('"+escapedUrl+"','user',"+to_string(toId)+","+to_string(fromId)+","+to_string(persistedServerTs)+")";
                        if(mysql_query(con,grantSql.c_str())!=0)
                            return fail(mysql_error(con),true);
                    }
                    if(mysql_query(con,"COMMIT")!=0)
                        return fail(mysql_error(con),true);
                    mysql_close(con);
                    inf.ctx["ok"]=true;
                    inf.ctx["server_ts"]=persistedServerTs;
                    inf.ctx["message_id"]=messageId;
                    inf.ctx["deduplicated"]=deduplicated;
                    inf.ctx["peer_msg"]=peerMessage;
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );

    wsserver->setFunction(
        "chat_send",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            const string clientMessageId=inf.ctx.count("client_msg_id")?any_cast<string>(inf.ctx["client_msg_id"]):string("");
            const long clientTs=inf.ctx.count("client_ts")?any_cast<long>(inf.ctx["client_ts"]):0;
            const string to=inf.ctx.count("to")?any_cast<string>(inf.ctx["to"]):string("");
            const bool ok=inf.ctx.count("ok") && any_cast<bool>(inf.ctx["ok"]);
            if(!ok)
            {
                const string error=inf.ctx.count("error")?any_cast<string>(inf.ctx["error"]):string("服务器错误");
                k.sendMessage(JsonHelper::createJson("type","chat_send","success",false,
                    "client_msg_id",clientMessageId,"client_ts",clientTs,"server_ts",0,
                    "message_id",-1,"to",to,"error",error));
                return 1;
            }
            const long messageId=any_cast<long>(inf.ctx["message_id"]);
            const long serverTs=any_cast<long>(inf.ctx["server_ts"]);
            const bool deduplicated=any_cast<bool>(inf.ctx["deduplicated"]);
            if(!deduplicated) sendToUser(any_cast<long>(inf.ctx["to_id"]),any_cast<string>(inf.ctx["peer_msg"]));
            {
                lock_guard<recursive_mutex> lock(g_state.mutex);
                latest_test[any_cast<long>(inf.ctx["from_id"])][any_cast<long>(inf.ctx["to_id"])]=serverTs;
            }
            k.sendMessage(JsonHelper::createJson("type","chat_send","success",true,
                "client_msg_id",clientMessageId,"client_ts",clientTs,"server_ts",serverTs,
                "message_id",messageId,"deduplicated",deduplicated,"to",to));
            return 1;
        }
    );

    wsserver->setFunction(
        "group_send",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            const auto sender=g_state.sessionSnapshot(inf.fd);
            if(!sender)
            {
                k.sendMessage(JsonHelper::createJson("type","group_send","success",false,"error","没有登陆"));
                return 1;
            }
            wsserver->putTask(
                [](WebSocketServerFDHandler&, WebSocketFDInformation& inf) -> int {
                    const auto sender=g_state.sessionSnapshot(inf.fd);
                    if(!sender)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("没有登陆");
                        return 1;
                    }
                    string groupIdText,clientTsText,keyEpochText,clientMessageId,payload;
                    JsonHelper::getValue(inf.message,groupIdText,"value","group_id");
                    JsonHelper::getValue(inf.message,clientTsText,"value","ts");
                    JsonHelper::getValue(inf.message,keyEpochText,"value","key_epoch");
                    JsonHelper::getValue(inf.message,clientMessageId,"value","client_msg_id");
                    if(!extractJsonObjectField(inf.message,"payload",payload)) payload.clear();
                    long groupId=0,clientTs=0,keyEpoch=0;
                    NumberStringConvertUtil::toLong(groupIdText,groupId);
                    NumberStringConvertUtil::toLong(clientTsText,clientTs);
                    NumberStringConvertUtil::toLong(keyEpochText,keyEpoch);
                    if(clientMessageId.empty()) clientMessageId=sttveil::makeOpaqueId("legacy_group_");
                    string payloadKind,payloadIv,payloadCiphertext,payloadFileUrl;
                    JsonHelper::getValue(payload,payloadKind,"value","kind");
                    JsonHelper::getValue(payload,payloadIv,"value","iv");
                    JsonHelper::getValue(payload,payloadCiphertext,"value","ciphertext");
                    JsonHelper::getValue(payload,payloadFileUrl,"value","file_url");
                    const bool groupPayloadOk=sttveil::isAllowedMessageKind(payloadKind) &&
                        !payloadIv.empty() &&
                        ((payloadKind=="text" && !payloadCiphertext.empty()) ||
                         ((payloadKind=="image" || payloadKind=="file") &&
                          ((!payloadCiphertext.empty()) ||
                           (!payloadFileUrl.empty() && sttveil::isValidEncryptedFileUrl(payloadFileUrl)))));
                    if(groupId<=0 || keyEpoch<=0 || payload.empty() || payload.size()>256*1024 ||
                       !groupPayloadOk || !sttveil::isValidClientMessageId(clientMessageId))
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("数据格式不对");
                        inf.ctx["group_id"]=groupId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["client_msg_id"]=clientMessageId;
                        return 1;
                    }
                    if(!isGroupMember(groupId,sender->id))
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("没有群权限");
                        inf.ctx["group_id"]=groupId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["client_msg_id"]=clientMessageId;
                        return 1;
                    }
                    if((payloadKind=="image" || payloadKind=="file") &&
                       !payloadFileUrl.empty() && !canAccessEncryptedFile(sender->id,payloadFileUrl))
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("file_access_denied");
                        inf.ctx["group_id"]=groupId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["client_msg_id"]=clientMessageId;
                        return 1;
                    }
                    const long currentEpoch=getGroupEpoch(groupId);
                    if(keyEpoch!=currentEpoch)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("group_key_epoch_mismatch");
                        inf.ctx["need_key_epoch"]=currentEpoch;
                        inf.ctx["group_id"]=groupId;
                        inf.ctx["client_ts"]=clientTs;
                        inf.ctx["client_msg_id"]=clientMessageId;
                        return 1;
                    }
                    inf.ctx["ok"]=false;
                    inf.ctx["from_id"]=sender->id;
                    inf.ctx["from_username"]=sender->username;
                    inf.ctx["group_id"]=groupId;
                    inf.ctx["key_epoch"]=keyEpoch;
                    inf.ctx["client_ts"]=clientTs;
                    inf.ctx["client_msg_id"]=clientMessageId;
                    inf.ctx["payload_raw"]=trimCopy(payload);
                    inf.ctx["file_url"]=(payloadKind=="image" || payloadKind=="file")?payloadFileUrl:string("");
                    inf.ctx["server_ts"]=static_cast<long>(sttveil::unixTimeMilliseconds());
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );

    wsserver->setFunction(
        "group_send",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            if(inf.ctx.count("error")) return 1;
            wsserver->putTask(
                [](WebSocketServerFDHandler&, WebSocketFDInformation& inf) -> int {
                    string dbErr;
                    MYSQL *con=connectDBNative(dbErr);
                    if(!con)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=dbErr.empty()?string("数据库连接失败"):dbErr;
                        return 1;
                    }
                    auto escape=[&](const string &src){
                        string out(src.size()*2+1,'\0');
                        const unsigned long n=mysql_real_escape_string(con,out.data(),src.data(),static_cast<unsigned long>(src.size()));
                        out.resize(n);
                        return out;
                    };
                    auto fail=[&](const string &error,bool rollback)->int{
                        if(rollback) mysql_query(con,"ROLLBACK");
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=error;
                        mysql_close(con);
                        return 1;
                    };
                    const long groupId=any_cast<long>(inf.ctx["group_id"]);
                    const long fromId=any_cast<long>(inf.ctx["from_id"]);
                    const long proposedServerTs=any_cast<long>(inf.ctx["server_ts"]);
                    const string clientMessageId=any_cast<string>(inf.ctx["client_msg_id"]);
                    const string fileUrl=inf.ctx.count("file_url")?any_cast<string>(inf.ctx["file_url"]):string("");
                    const string messageUid=sttveil::makeOpaqueId("gmsg_");
                    if(mysql_query(con,"START TRANSACTION")!=0)
                        return fail(mysql_error(con),false);

                    // 与邀请/踢人/退群使用同一锁顺序：先锁群，再确认发送者仍是成员。
                    // 这样成员变更和消息写入之间不会出现 TOCTOU 竞态。
                    const string membershipSql=
                        "SELECT g.key_epoch,gm.muted_until FROM t_group g "
                        "JOIN t_group_member gm ON gm.group_id=g.id AND gm.user_id="+to_string(fromId)+
                        " WHERE g.id="+to_string(groupId)+" FOR UPDATE";
                    if(mysql_query(con,membershipSql.c_str())!=0)
                        return fail(mysql_error(con),true);
                    MYSQL_RES *membershipRes=mysql_store_result(con);
                    MYSQL_ROW membershipRow=membershipRes?mysql_fetch_row(membershipRes):nullptr;
                    if(!membershipRow || !membershipRow[0])
                    {
                        if(membershipRes) mysql_free_result(membershipRes);
                        return fail("没有群权限",true);
                    }
                    long lockedEpoch=1;
                    NumberStringConvertUtil::toLong(string(membershipRow[0]),lockedEpoch);
                    long mutedUntil=0;
                    if(membershipRow[1]) NumberStringConvertUtil::toLong(string(membershipRow[1]),mutedUntil);
                    mysql_free_result(membershipRes);
                    const long nowMs=static_cast<long>(sttveil::unixTimeMilliseconds());
                    if(mutedUntil>nowMs)
                    {
                        return fail("group_muted",true);
                    }
                    const long requestedEpoch=any_cast<long>(inf.ctx["key_epoch"]);
                    if(lockedEpoch!=requestedEpoch)
                    {
                        mysql_query(con,"ROLLBACK");
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("group_key_epoch_mismatch");
                        inf.ctx["need_key_epoch"]=lockedEpoch;
                        mysql_close(con);
                        return 1;
                    }

                    vector<long> recipientSnapshot;
                    const string recipientsSql=
                        "SELECT user_id FROM t_group_member WHERE group_id="+to_string(groupId)+" ORDER BY user_id";
                    if(mysql_query(con,recipientsSql.c_str())!=0)
                        return fail(mysql_error(con),true);
                    MYSQL_RES *recipientsRes=mysql_store_result(con);
                    if(!recipientsRes && mysql_field_count(con)!=0)
                        return fail(mysql_error(con),true);
                    if(recipientsRes)
                    {
                        MYSQL_ROW recipientRow;
                        while((recipientRow=mysql_fetch_row(recipientsRes))!=nullptr)
                        {
                            if(!recipientRow[0]) continue;
                            long recipientId=0;
                            NumberStringConvertUtil::toLong(string(recipientRow[0]),recipientId);
                            if(recipientId>0) recipientSnapshot.push_back(recipientId);
                        }
                        mysql_free_result(recipientsRes);
                    }
                    const string sql=
                        "INSERT INTO t_group_message(group_id,from_id,payload_json,ts,message_uid,client_msg_id,server_ts) VALUES("+
                        to_string(groupId)+","+to_string(fromId)+",'{}',"+to_string(proposedServerTs)+",'"+
                        escape(messageUid)+"','"+escape(clientMessageId)+"',"+to_string(proposedServerTs)+") "
                        "ON DUPLICATE KEY UPDATE id=LAST_INSERT_ID(id)";
                    if(mysql_query(con,sql.c_str())!=0)
                        return fail(mysql_error(con),true);

                    const long messageId=static_cast<long>(mysql_insert_id(con));
                    const bool deduplicated=mysql_affected_rows(con)==0;
                    long persistedServerTs=proposedServerTs;
                    string peerMessage;
                    if(deduplicated)
                    {
                        const string selectExisting=
                            "SELECT payload_json,COALESCE(NULLIF(server_ts,0),ts) FROM t_group_message WHERE id="+
                            to_string(messageId)+" LIMIT 1";
                        if(mysql_query(con,selectExisting.c_str())!=0)
                            return fail(mysql_error(con),true);
                        MYSQL_RES *existing=mysql_store_result(con);
                        MYSQL_ROW row=existing?mysql_fetch_row(existing):nullptr;
                        unsigned long *lengths=existing?mysql_fetch_lengths(existing):nullptr;
                        if(!row || !row[0] || !lengths)
                        {
                            if(existing) mysql_free_result(existing);
                            return fail("去重群消息读取失败",true);
                        }
                        peerMessage.assign(row[0],lengths[0]);
                        if(row[1]) NumberStringConvertUtil::toLong(string(row[1],lengths[1]),persistedServerTs);
                        mysql_free_result(existing);
                    }
                    else
                    {
                        peerMessage=JsonHelper::createJson(
                            "type","group_recv",
                            "group_id",groupId,
                            "key_epoch",any_cast<long>(inf.ctx["key_epoch"]),
                            "from",any_cast<string>(inf.ctx["from_username"]),
                            "client_msg_id",clientMessageId,
                            "client_ts",any_cast<long>(inf.ctx["client_ts"]),
                            "server_ts",persistedServerTs,
                            "ts",persistedServerTs,
                            "message_id",messageId,
                            "payload",JsonHelper::toJsonArray(any_cast<string>(inf.ctx["payload_raw"])));
                        const string update="UPDATE t_group_message SET payload_json='"+escape(peerMessage)+"' WHERE id="+to_string(messageId);
                        if(mysql_query(con,update.c_str())!=0)
                            return fail(mysql_error(con),true);
                    }
                    if(!deduplicated && !fileUrl.empty())
                    {
                        const string grantSql=
                            "INSERT IGNORE INTO t_file_grant(file_url,scope_type,scope_id,created_by,created_at) VALUES('"+
                            escape(fileUrl)+"','group',"+to_string(groupId)+","+to_string(fromId)+","+
                            to_string(persistedServerTs)+")";
                        if(mysql_query(con,grantSql.c_str())!=0)
                            return fail(mysql_error(con),true);
                    }
                    if(mysql_query(con,"COMMIT")!=0)
                        return fail(mysql_error(con),true);
                    mysql_close(con);
                    inf.ctx["ok"]=true;
                    inf.ctx["server_ts"]=persistedServerTs;
                    inf.ctx["message_id"]=messageId;
                    inf.ctx["deduplicated"]=deduplicated;
                    inf.ctx["peer_msg"]=peerMessage;
                    inf.ctx["recipients"]=move(recipientSnapshot);
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );

    wsserver->setFunction(
        "group_send",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            const long groupId=inf.ctx.count("group_id")?any_cast<long>(inf.ctx["group_id"]):0;
            const long clientTs=inf.ctx.count("client_ts")?any_cast<long>(inf.ctx["client_ts"]):0;
            const string clientMessageId=inf.ctx.count("client_msg_id")?any_cast<string>(inf.ctx["client_msg_id"]):string("");
            const bool ok=inf.ctx.count("ok") && any_cast<bool>(inf.ctx["ok"]);
            if(!ok)
            {
                const string error=inf.ctx.count("error")?any_cast<string>(inf.ctx["error"]):string("服务器错误");
                const long needEpoch=inf.ctx.count("need_key_epoch")?any_cast<long>(inf.ctx["need_key_epoch"]):getGroupEpoch(groupId);
                k.sendMessage(JsonHelper::createJson("type","group_send","success",false,
                    "group_id",groupId,"client_msg_id",clientMessageId,"client_ts",clientTs,
                    "server_ts",0,"message_id",-1,"error",error,"need_key_epoch",needEpoch));
                return 1;
            }
            const bool deduplicated=any_cast<bool>(inf.ctx["deduplicated"]);
            if(!deduplicated)
            {
                const auto recipients=inf.ctx.count("recipients")
                    ? any_cast<vector<long>>(inf.ctx["recipients"])
                    : vector<long>{};
                for(long userId:recipients)
                    if(userId!=any_cast<long>(inf.ctx["from_id"]))
                        sendToUser(userId,any_cast<string>(inf.ctx["peer_msg"]));
            }
            k.sendMessage(JsonHelper::createJson("type","group_send","success",true,
                "group_id",groupId,"key_epoch",any_cast<long>(inf.ctx["key_epoch"]),
                "client_msg_id",clientMessageId,"client_ts",clientTs,
                "server_ts",any_cast<long>(inf.ctx["server_ts"]),
                "message_id",any_cast<long>(inf.ctx["message_id"]),
                "deduplicated",deduplicated));
            return 1;
        }
    );

    wsserver->setFunction(
        "chat_read",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            const auto reader=g_state.sessionSnapshot(inf.fd);
            if(!reader)
            {
                k.sendMessage(JsonHelper::createJson("type","chat_read_ack","success",false,"error","没有登陆"));
                return 1;
            }
            wsserver->putTask(
                [](WebSocketServerFDHandler&, WebSocketFDInformation& inf) -> int {
                    const auto reader=g_state.sessionSnapshot(inf.fd);
                    if(!reader)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("没有登陆");
                        return 1;
                    }
                    string peer,readTsText;
                    JsonHelper::getValue(inf.message,peer,"value","peer");
                    JsonHelper::getValue(inf.message,readTsText,"value","last_read_ts");
                    long readTs=0;
                    NumberStringConvertUtil::toLong(readTsText,readTs);
                    const long peerId=getUserId(peer);
                    if(peer.empty() || readTs<=0 || peerId<=0)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string("数据格式不对");
                        inf.ctx["peer"]=peer;
                        inf.ctx["ts"]=readTs;
                        return 1;
                    }
                    string dbErr;
                    MYSQL *con=connectDBNative(dbErr);
                    if(!con)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=dbErr.empty()?string("数据库连接失败"):dbErr;
                        inf.ctx["peer"]=peer;
                        inf.ctx["ts"]=readTs;
                        return 1;
                    }
                    const string sql="INSERT INTO t_read_receipt(user_id,peer_id,last_read_ts) VALUES("+
                        to_string(reader->id)+","+to_string(peerId)+","+to_string(readTs)+") "
                        "ON DUPLICATE KEY UPDATE last_read_ts=GREATEST(last_read_ts,VALUES(last_read_ts)), updated_at=CURRENT_TIMESTAMP";
                    if(mysql_query(con,sql.c_str())!=0)
                    {
                        inf.ctx["ok"]=false;
                        inf.ctx["error"]=string(mysql_error(con));
                        mysql_close(con);
                        inf.ctx["peer"]=peer;
                        inf.ctx["ts"]=readTs;
                        return 1;
                    }
                    mysql_close(con);
                    inf.ctx["ok"]=true;
                    inf.ctx["reader_id"]=reader->id;
                    inf.ctx["reader_username"]=reader->username;
                    inf.ctx["peer_id"]=peerId;
                    inf.ctx["peer"]=peer;
                    inf.ctx["ts"]=readTs;
                    return 1;
                },
                k,
                inf
            );
            return 0;
        }
    );

    wsserver->setFunction(
        "chat_read",
        [](WebSocketServerFDHandler& k, WebSocketFDInformation& inf) -> int {
            const bool ok=inf.ctx.count("ok") && any_cast<bool>(inf.ctx["ok"]);
            const string peer=inf.ctx.count("peer")?any_cast<string>(inf.ctx["peer"]):string("");
            const long readTs=inf.ctx.count("ts")?any_cast<long>(inf.ctx["ts"]):0;
            if(!ok)
            {
                k.sendMessage(JsonHelper::createJson("type","chat_read_ack","success",false,
                    "peer",peer,"ts",readTs,"error",inf.ctx.count("error")?any_cast<string>(inf.ctx["error"]):string("服务器错误")));
                return 1;
            }
            {
                lock_guard<recursive_mutex> lock(g_state.mutex);
                auto &value=pop_test[any_cast<long>(inf.ctx["reader_id"])][any_cast<long>(inf.ctx["peer_id"])];
                value=max(value,readTs);
            }
            k.sendMessage(JsonHelper::createJson("type","chat_read_ack","success",true,"peer",peer,"ts",readTs));
            sendToUser(any_cast<long>(inf.ctx["peer_id"]),JsonHelper::createJson(
                "type","chat_read","peer",any_cast<string>(inf.ctx["reader_username"]),"last_read_ts",readTs));
            return 1;
        }
    );

    wsserver->setCloseFun([](const int &fd)->void
    {
        clearLoginChallenge(fd);
        g_state.detachSession(fd,g_authCfg.resume_grace_seconds*1000LL);
    });
    wsserver->setTimeOutTime(1);
    if(!wsserver->startListen(g_wsCfg.listen_port, g_wsCfg.listen_threads))
    {
        lf->writeLog("启动失败: WebSocket 端口监听失败");
        httpserver->close();
        return 1;
    }

    thread maintenanceThread([]{
        while(!g_shutdownRequested.load())
        {
            for(int i=0;i<60*60 && !g_shutdownRequested.load();++i)
                std::this_thread::sleep_for(std::chrono::seconds(1));
            if(g_shutdownRequested.load()) break;
            lf->writeLog("每小时刷新空闲数据库连接...");
            {
                unique_lock<mutex> lock(conn_pool_mutex);
                while(!conn_pool.empty())
                {
                    SAConnection *connection=conn_pool.front();
                    conn_pool.pop();
                    disconnectDB(connection);
                }
            }
            const auto nowForSessions=sttveil::unixTimeMilliseconds();
            const auto expiredOnline=g_state.expiredOnlineIndices(nowForSessions);
            const auto expiredSessions=g_state.cleanupExpiredSessions(nowForSessions);
            for(long fd:expiredOnline) if(wsserver) wsserver->close(fd);
            if(expiredSessions>0) lf->writeLog("已清理过期会话: "+to_string(expiredSessions));
            if(g_uploadStore)
            {
                const auto removed=g_uploadStore->cleanupExpired(sttveil::unixTimeMilliseconds());
                if(removed>0) lf->writeLog("已清理过期分片上传: "+to_string(removed));
            }
            // 安全审计、已撤销设备和历史邀请都有明确保留期，避免数据库无限增长。
            SAConnection *cleanupCon=getConn();
            if(cleanupCon)
            {
                try
                {
                    const long long now=sttveil::unixTimeMilliseconds();
                    const long long dayMs=24LL*60LL*60LL*1000LL;
                    SACommand expireInvites(cleanupCon,
                        "UPDATE t_group_invitation SET status='expired',responded_at=:now "
                        "WHERE status='pending' AND expires_at<:now");
                    expireInvites.Param("now").setAsLong()=static_cast<long>(now); expireInvites.Execute();
                    SACommand removeInvites(cleanupCon,
                        "DELETE FROM t_group_invitation WHERE status<>'pending' AND COALESCE(responded_at,created_at)<:cutoff");
                    removeInvites.Param("cutoff").setAsLong()=static_cast<long>(now-dayMs*g_authCfg.invitation_retention_days); removeInvites.Execute();
                    SACommand removeEvents(cleanupCon,"DELETE FROM t_security_event WHERE created_at<:cutoff");
                    removeEvents.Param("cutoff").setAsLong()=static_cast<long>(now-dayMs*g_authCfg.security_event_retention_days); removeEvents.Execute();
                    SACommand removeDevices(cleanupCon,"DELETE FROM t_device WHERE revoked_at IS NOT NULL AND revoked_at<:cutoff");
                    removeDevices.Param("cutoff").setAsLong()=static_cast<long>(now-dayMs*g_authCfg.revoked_device_retention_days); removeDevices.Execute();
                    backPool(cleanupCon);
                }
                catch(SAException &e)
                {
                    if(lf) lf->writeLog("维护数据清理失败: "+string(e.ErrText().GetMultiByteChars()));
                    disconnectDB(cleanupCon);
                }
            }
        }
    });

    const int terminationSignal=ServerSetting::waitForTerminationSignal();
    g_shutdownRequested.store(true);
    lf->writeLog("收到退出信号 "+to_string(terminationSignal)+"，开始优雅关闭...");
    if(maintenanceThread.joinable()) maintenanceThread.join();
    if(httpserver) httpserver->close();
    if(wsserver) wsserver->close();
    {
        unique_lock<mutex> lock(conn_pool_mutex);
        while(!conn_pool.empty())
        {
            SAConnection *connection=conn_pool.front();
            conn_pool.pop();
            disconnectDB(connection);
        }
    }
    if(httpserver){ delete httpserver; httpserver=nullptr; }
    if(wsserver){ delete wsserver; wsserver=nullptr; }
    if(lf){ delete lf; lf=nullptr; }
    return 0;
}
