#pragma once
#include <algorithm>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace longan {
// View indices never replace the installed-game index used by launch and delete.
struct library_catalog {
  int group=0, order=0;
  std::string query, remembered;
  std::vector<int> indices, slots;
  static constexpr const wchar_t* groups[]={L"All games",L"Recent",L"Favorites",L"Up next",L"Finished"};
  static constexpr const wchar_t* sorts[]={L"A–Z",L"Z–A",L"Playtime",L"Last played"};
  static constexpr char keys[]="ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
  static std::string fold(std::string text) {
    for (auto& c:text) if (c>='A' && c<='Z') c=char(c-'A'+'a');
    return text;
  }
  int count() const { return int(indices.size()); }
  int slot(int index) const {return index<0 || index>=int(slots.size()) ? -1 : slots[index];}
  int game(int pos) const {return pos<0 || pos>=count() ? -1 : indices[pos];}
  int move(int index,int dx,int dy) const {
    if (!count()) return index;
    const int s=std::max(0,slot(index));
    if (dy) {
      const int row=s/4+dy;
      return row<0 || row>(count()-1)/4 ? index : game(std::min(count()-1,4*row+s%4));
    }
    return game(std::clamp(s+dx,s-s%4,std::min(count()-1,s-s%4+3)));
  }
  void erase() {
    if (query.empty()) return;
    auto last=query.size()-1;
    while (last && (static_cast<unsigned char>(query[last])&0xc0)==0x80) --last;
    query.resize(last);
  }
  void key(int button) {
    if (button>=0 && button<5) {group=button;order=group==1?3:0;}
    else if (button>=5 && button<9) order=button-5;
    else if (button==9) {group=order=0;query.clear();}
    else if (button>=10 && button<=46 && query.size()<48)
      query+=button==46?' ':keys[button-10];
    else if (button==47) erase();
    else if (button==48) query.clear();
  }
  static int neighbor(int i,int dx,int dy) {
    int cols=i<10?5:10;
    if (dy<0 && i>=10 && i<20) return 5+(i-10)/2;
    if (dy>0 && i>=5 && i<10) return 10+(i-5)*2;
    if (dy) return i+dy*cols<0 || i+dy*cols>=50 ? i : i+dy*cols;
    return std::clamp(i+dx,i-i%cols,i-i%cols+cols-1);
  }
  template<class Games,class Records>
  int rebuild(const Games& games,const Records& records,const std::vector<std::string>& recent,
              int selected) {
    indices.clear();
    slots.assign(games.size(),-1);
    const auto term=fold(query);
    struct info {std::string name; uint64_t seconds,when; int rank;};
    std::vector<info> keys_by_index(games.size());
    for(int i=0;i<int(games.size());++i) {
      const auto& key=games[i].name;
      const auto it=records.find(key);
      const auto* r=it==records.end()?nullptr:&it->second;
      const int rank=int(std::find(recent.begin(),recent.end(),key)-recent.begin());
      if (group==1 && rank==int(recent.size()) && (!r || !r->sessions)) continue;
      if (group==2 && (!r || !r->favorite)) continue;
      if (group>=3 && (!r || r->collection!=group-2)) continue;
      auto name=fold(key);
      if (name.find(term)==std::string::npos) continue;
      keys_by_index[i]={std::move(name),r?r->seconds:0,r?r->last_played:0,rank};
      indices.push_back(i);
    }
    std::stable_sort(indices.begin(),indices.end(),[&](int i,int j){
      auto& a=keys_by_index[i];auto& b=keys_by_index[j];
      if (order==2 && a.seconds!=b.seconds) return a.seconds>b.seconds;
      if (order==3 && a.when!=b.when) return a.when>b.when;
      if (order==3 && a.rank!=b.rank) return a.rank<b.rank;
      return order==1 ? a.name>b.name : a.name<b.name;
    });
    for(int i=0;i<count();++i) slots[game(i)]=i;
    return count() && slot(selected)<0 ? game(0) : selected;
  }
};
inline library_catalog catalog;
inline std::wstring last_played_date(uint64_t when) {
  if (!when) return {};
  const auto stamp=static_cast<std::time_t>(when);
  std::tm date{};
#ifdef _WIN32
  if (localtime_s(&date,&stamp)) return {};
#else
  if (!localtime_r(&stamp,&date)) return {};
#endif
  wchar_t out[48]{};
  std::wcsftime(out,48,L"%b %d, %Y",&date);
  return out;
}
}
