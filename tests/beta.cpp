#include "BetaRules.h"
#include <cassert>
#include <iostream>
int main()
{
	using namespace TS::BetaRules;
	assert(SelectSource(7,3,true,true)==3 && SelectSource(3,7,true,true)==3);
	assert(SelectSource(7,3,true,false)==7 && SelectSource(7,3,false,true)==7);
	assert(SelectSource(7,0,true,true)==7);
	float x{};
	unsigned id{};
	assert(Read("3.5",x) && x==3.5f);
	for (auto s: {"nan","inf","-inf","1x",""," 1","1e9999"}) assert(!Read(s,x));
	assert(!Read("-1",id) && !Read("14x",id));
	assert(Wins(3,9,1,1) && !Wins(1,1,3,9));
	assert(Wins(2,1,2,9) && !Wins(2,9,2,1));
	assert(!Wins(2,0,1,1));
	assert(Interval(true,0)<Interval(false,200) && Interval(false,200)<Interval(false,1));
	assert(CanAlign(false,true,25,false) && !CanAlign(false,false,25,false));
	assert(!CanAlign(false,true,80,false) && !CanAlign(true,false,80,true));
	assert(CanAlign(true,false,80,false) && !CanAlign(true,false,170,false));
	for (unsigned i=0;i<6;i++) for(unsigned j=0;j<6;j++)
		assert(AdvanceObjective(i,j)==((!i && j==1)||(i==1 && (j==3 || j==5))));
	std::cout<<"Beta guard tests passed\n";
}
