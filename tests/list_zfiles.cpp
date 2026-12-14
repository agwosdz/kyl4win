#include <zarchive/zarchivereader.h>
#include <cstdio>
#include <string>
static void walk(ZArchiveReader* r, ZArchiveNodeHandle n, const std::string& pre){
  uint32_t c=r->GetDirEntryCount(n);
  for(uint32_t i=0;i<c;i++){ZArchiveReader::DirEntry d;
    if(!r->GetDirEntry(n,i,d))continue;
    std::string p=pre+std::string(d.name);
    if(d.isFile){ZArchiveNodeHandle h=r->LookUp(p,true,false);printf("%s\t%llu\n",p.c_str(),(unsigned long long)r->GetFileSize(h));}
    else{printf("%s/\n",p.c_str());walk(r,r->LookUp(p,false,true),p+"/");}
  }
}
int main(int c,char**v){if(c<2){fprintf(stderr,"usage: list_zfiles <zar>\n");return 2;}
  ZArchiveReader* r=ZArchiveReader::OpenFromFile(v[1]);if(!r){fprintf(stderr,"open failed\n");return 1;}
  walk(r,0,"");return 0;}
